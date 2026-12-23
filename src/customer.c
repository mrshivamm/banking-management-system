#include "customer.h"
#include "common.h"
#include "utils.h"
#include "session_manager.h"
#include "transaction.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <limits.h>
#include <errno.h>
#include <math.h>


static void view_balance(int sock, int cid) {
    int bank_lock = lock_bank_transactions();
    if (bank_lock < 0) { send_message(sock, "Could not lock account records\n"); return; }
    FILE *fp = fopen(DATA_DIR "/customers.csv", "r");
    if (!fp) { unlock_bank_transactions(bank_lock); send_message(sock, "Error\n"); return; }

    char line[256], msg[100];
    fgets(line, sizeof(line), fp); //Reads Header and dont process it and goes to next line

    while (fgets(line, sizeof(line), fp)) { //Returns Null at end of all line
        int id, active;
        char user[50], pass[50];
        double balance;

        trim_string(line);

        if (sscanf(line, "%d,%49[^,],%49[^,],%lf,%d", &id, user, pass, &balance, &active) == 5) {
            if (id == cid) {
                snprintf(msg, 100, "Balance: %.2f\n", balance);
                send_message(sock, msg);
                break;
            }
        }
    }
    fclose(fp);
    if (unlock_bank_transactions(bank_lock) != 0) perror("unlock_bank_transactions after balance view");
}

#include <math.h>
#include <errno.h>
#include <limits.h>

static int add_transaction(int cid, const char *type, double amt, double bal) {
    FILE *fp = fopen(DATA_DIR "/transactions.csv", "a");
    if (!fp) return -1;

    time_t now = time(NULL);
    struct tm tm_now;
    char timestamp[50];
    if (localtime_r(&now, &tm_now) == NULL ||
        strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", &tm_now) == 0) {
        fclose(fp);
        return -1;
    }

    int ok = fprintf(fp, "%d,%s,%.2f,%.2f,%s\n", cid, type, amt, bal, timestamp) >= 0;
    if (ok && fflush(fp) != 0) ok = 0;
    if (ok && fsync(fileno(fp)) != 0) ok = 0;
    if (fclose(fp) != 0) ok = 0;
    return ok ? 0 : -1;
}

static void update_balance(int sock, int cid, double amount, int is_deposit)
{
    if (!isfinite(amount) || amount <= 0.0) {
        send_message(sock, "Invalid amount. Amount must be greater than zero.\n");
        return;
    }

    /* A stable lock file serializes financial operations across processes. */
    int transaction_lock = lock_bank_transactions();
    if (transaction_lock < 0) {
        send_message(sock, "Could not lock financial records\n");
        return;
    }

    if (bank_transaction_begin() != 0) {
        unlock_bank_transactions(transaction_lock);
        send_message(sock, "Could not prepare transaction journal\n");
        return;
    }

    const char *path = DATA_DIR "/customers.csv";
    char tmp_path[] = DATA_DIR "/customers.tmp.XXXXXX";
    int source_fd = open(path, O_RDONLY);
    if (source_fd < 0) {
        (void)bank_transaction_rollback();
        unlock_bank_transactions(transaction_lock);
        send_message(sock, "Error opening customers file\n");
        return;
    }

    FILE *fp = fdopen(source_fd, "r");
    int tmp_fd = mkstemp(tmp_path);
    FILE *tmp = tmp_fd >= 0 ? fdopen(tmp_fd, "w") : NULL;
    if (!fp || !tmp) {
        if (fp) fclose(fp); else close(source_fd);
        if (tmp) fclose(tmp); else if (tmp_fd >= 0) close(tmp_fd);
        if (tmp_fd >= 0) unlink(tmp_path);
        (void)bank_transaction_rollback();
        unlock_bank_transactions(transaction_lock);
        send_message(sock, "Error creating transaction workspace\n");
        return;
    }

    char line[512];
    int found = 0, invalid = 0, insufficient = 0;
    double new_balance = 0.0;

    if (!fgets(line, sizeof(line), fp) || fputs(line, tmp) == EOF)
        invalid = 1;

    while (!invalid && fgets(line, sizeof(line), fp)) {
        int id, active;
        char user[50], pass[50];
        double balance;
        if (!strchr(line, '\n') && !feof(fp)) { invalid = 1; break; }
        trim_string(line);
        if (sscanf(line, "%d,%49[^,],%49[^,],%lf,%d",
                   &id, user, pass, &balance, &active) != 5 ||
            !isfinite(balance) || balance < 0.0) {
            invalid = 1;
            break;
        }

        if (id == cid) {
            if (found) { invalid = 1; break; }
            found = 1;
            if (!active) { invalid = 1; break; }
            if (is_deposit) {
                if (amount > 1e15 - balance) { invalid = 1; break; }
                balance += amount;
            } else {
                if (balance < amount) { insufficient = 1; break; }
                balance -= amount;
            }
            new_balance = balance;
        }

        if (fprintf(tmp, "%d,%s,%s,%.2f,%d\n",
                    id, user, pass, balance, active) < 0) {
            invalid = 1;
            break;
        }
    }
    if (ferror(fp)) invalid = 1;
    if (fclose(fp) != 0) invalid = 1;
    if (fflush(tmp) != 0 || fsync(fileno(tmp)) != 0) invalid = 1;
    if (fclose(tmp) != 0) invalid = 1;

    if (!found || invalid || insufficient) {
        unlink(tmp_path);
        (void)bank_transaction_rollback();
        unlock_bank_transactions(transaction_lock);
        if (insufficient) send_message(sock, "Insufficient balance\n");
        else if (!found && !invalid) send_message(sock, "Customer not found\n");
        else send_message(sock, "Could not safely update customer records\n");
        return;
    }

    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        (void)bank_transaction_rollback();
        unlock_bank_transactions(transaction_lock);
        send_message(sock, "Error saving updated balance\n");
        return;
    }

    /* Ledger and balance are covered by the same recovery journal. */
    int log_ok = add_transaction(cid, is_deposit ? "DEPOSIT" : "WITHDRAWAL",
                                 amount, new_balance) == 0;
    if (!log_ok || bank_transaction_commit() != 0) {
        int rollback_ok = bank_transaction_rollback() == 0;
        unlock_bank_transactions(transaction_lock);
        send_message(sock, rollback_ok
            ? "Transaction failed; original balances and ledger restored\n"
            : "CRITICAL: transaction recovery failed; stop the server and recover the journal\n");
        return;
    }
    unlock_bank_transactions(transaction_lock);

    char msg[BUFFER_SIZE];
    snprintf(msg, sizeof(msg), "Success! New balance: %.2f\n", new_balance);
    send_message(sock, msg);
}

static void transfer_funds(int sock, int cid)
{
    char buf[BUFFER_SIZE];
    char response[BUFFER_SIZE] = "Transfer failed\n";

    /* Read and validate recipient ID */
    send_message(sock, "Enter recipient ID: ");

    if (!read_input(sock, buf, sizeof(buf)))
        return;

    errno = 0;
    char *end;
    long rid = strtol(buf, &end, 10);

    while (*end == ' ' || *end == '\t')
        end++;

    if (errno == ERANGE || end == buf || *end != '\0' ||
        rid <= 0 || rid > INT_MAX || rid == cid) {
        send_message(sock, "Invalid recipient ID\n");
        return;
    }

    int recipient_id = (int)rid;

    /* Read and validate amount */
    send_message(sock, "Enter amount: ");

    if (!read_input(sock, buf, sizeof(buf)))
        return;

    errno = 0;
    end = NULL;
    double amount = strtod(buf, &end);

    while (*end == ' ' || *end == '\t')
        end++;

    if (errno == ERANGE || end == buf || *end != '\0' ||
        !isfinite(amount) || amount <= 0) {
        send_message(sock, "Invalid amount\n");
        return;
    }

    char path[256];
    char tmp_path[320];

    snprintf(path, sizeof(path), "%s/customers.csv", DATA_DIR);
    snprintf(tmp_path, sizeof(tmp_path),
             "%s/customers.tmp.XXXXXX", DATA_DIR);

    FILE *fp = NULL;
    FILE *tmp = NULL;
    int temp_fd = -1;
    int transaction_lock = -1;
    int renamed = 0;
    int journal_started = 0;

    int sender_count = 0;
    int recipient_count = 0;
    int insufficient = 0;

    double sender_balance = 0.0;
    double recipient_balance = 0.0;

    /* Cross-process lock shared by every financial operation. */
    transaction_lock = lock_bank_transactions();
    if (transaction_lock < 0) {
        send_message(sock, "Synchronization error\n");
        return;
    }

    if (bank_transaction_begin() != 0) {
        snprintf(response, sizeof(response),
                 "Could not prepare transaction journal\n");
        goto cleanup;
    }
    journal_started = 1;

    fp = fopen(path, "r");

    if (fp == NULL) {
        snprintf(response, sizeof(response),
                 "Error opening customers file\n");
        goto cleanup;
    }

    /* Create a unique temporary file in the same directory. */
    temp_fd = mkstemp(tmp_path);

    if (temp_fd == -1) {
        snprintf(response, sizeof(response),
                 "Error creating temporary file\n");
        goto cleanup;
    }

    tmp = fdopen(temp_fd, "w");

    if (tmp == NULL) {
        close(temp_fd);
        temp_fd = -1;

        snprintf(response, sizeof(response),
                 "Error opening temporary stream\n");
        goto cleanup;
    }

    /* fdopen now owns temp_fd. */
    temp_fd = -1;

    char line[256];
    char record[256];

    /* Preserve the existing CSV header. */
    if (fgets(line, sizeof(line), fp) == NULL) {
        snprintf(response, sizeof(response),
                 "Invalid customers file\n");
        goto cleanup;
    }

    if (fputs(line, tmp) == EOF) {
        snprintf(response, sizeof(response),
                 "Error writing temporary file\n");
        goto cleanup;
    }

    while (fgets(line, sizeof(line), fp) != NULL) {
        int id, active;
        char user[50], pass[50];
        double balance;

        /* Keep the original line intact if parsing fails. */
        snprintf(record, sizeof(record), "%s", line);
        trim_string(record);

        int fields = sscanf(
            record,
            "%d,%49[^,],%49[^,],%lf,%d",
            &id, user, pass, &balance, &active
        );

        if (fields != 5) {
            if (fputs(line, tmp) == EOF) {
                snprintf(response, sizeof(response),
                         "Error writing customer records\n");
                goto cleanup;
            }

            continue;
        }

        trim_string(user);
        trim_string(pass);

        if (id == cid) {
            sender_count++;

            if (!active) {
                snprintf(response, sizeof(response),
                         "Sender account is inactive\n");
                goto cleanup;
            }

            if (balance < amount) {
                insufficient = 1;
            } else {
                balance -= amount;
                sender_balance = balance;
            }
        }

        if (id == recipient_id) {
            recipient_count++;

            if (!active) {
                snprintf(response, sizeof(response),
                         "Recipient account is inactive\n");
                goto cleanup;
            }

            balance += amount;
            recipient_balance = balance;

            if (!isfinite(balance)) {
                snprintf(response, sizeof(response),
                         "Invalid resulting balance\n");
                goto cleanup;
            }
        }

        if (fprintf(tmp, "%d,%s,%s,%.2f,%d\n",
                    id, user, pass, balance, active) < 0) {
            snprintf(response, sizeof(response),
                     "Error writing customer records\n");
            goto cleanup;
        }
    }

    if (ferror(fp) || ferror(tmp)) {
        snprintf(response, sizeof(response),
                 "File read/write error\n");
        goto cleanup;
    }

    if (sender_count != 1 || recipient_count != 1) {
        snprintf(response, sizeof(response),
                 "Invalid accounts\n");
        goto cleanup;
    }

    if (insufficient) {
        snprintf(response, sizeof(response),
                 "Insufficient balance\n");
        goto cleanup;
    }

    if (fclose(fp) != 0) {
        fp = NULL;

        snprintf(response, sizeof(response),
                 "Error closing customers file\n");
        goto cleanup;
    }

    fp = NULL;

    if (fclose(tmp) != 0) {
        tmp = NULL;

        snprintf(response, sizeof(response),
                 "Error finalizing temporary file\n");
        goto cleanup;
    }

    tmp = NULL;

    /*
     * Atomic pathname replacement on the same filesystem,
     * provided the filesystem supports the usual rename semantics.
     */
    if (rename(tmp_path, path) != 0) {
        snprintf(response, sizeof(response),
                 "Error replacing customers file\n");
        goto cleanup;
    }

    renamed = 1;

    /* Commit only after both balance and ledger updates have been persisted. */
    if (add_transaction(cid, "TRANSFER_OUT", amount, sender_balance) != 0 ||
        add_transaction(recipient_id, "TRANSFER_IN", amount, recipient_balance) != 0 ||
        bank_transaction_commit() != 0) {
        if (bank_transaction_rollback() == 0) {
            snprintf(response, sizeof(response),
                     "Transfer failed; original balances and ledger restored\n");
        } else {
            snprintf(response, sizeof(response),
                     "CRITICAL: transfer recovery failed; stop the server and recover the journal\n");
        }
    } else {
        journal_started = 0;
        snprintf(response, sizeof(response),
                 "Transfer successful! Balance: %.2f\n", sender_balance);
    }

cleanup:
    if (journal_started) {
        if (bank_transaction_rollback() != 0) {
            snprintf(response, sizeof(response),
                     "CRITICAL: transaction recovery failed; stop the server and recover the journal\n");
        }
    }
    if (fp != NULL)
        fclose(fp);

    if (tmp != NULL)
        fclose(tmp);

    if (temp_fd != -1)
        close(temp_fd);

    if (!renamed && tmp_path[0] != '\0')
        unlink(tmp_path);

    if (transaction_lock >= 0)
        unlock_bank_transactions(transaction_lock);

    send_message(sock, response);
}

// NEW: Enhanced loan application with type and tenure
static void apply_loan_locked_impl(int sock, int cid) {
    char buf[BUFFER_SIZE];

    send_message(sock, "=== Welcome to Loan Portal ===\n");

    send_message(sock, "Enter loan amount: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    double amount = atof(buf);

    if (amount <= 0) {
        send_message(sock, "Invalid amount\n");
        return;
    }

    send_message(sock, "Enter loan type (Personal/Home/Education): ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    char loan_type[50];
    strcpy(loan_type, buf);
    trim_string(loan_type);

    send_message(sock, "Enter tenure (years): ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    int tenure = atoi(buf);

    if (tenure <= 0) {
        send_message(sock, "Invalid tenure\n");
        return;
    }

    if (!isfinite(amount) || amount <= 0.0 || amount > 1e15) {
        send_message(sock, "Invalid loan amount\n");
        return;
    }

    if (strchr(loan_type, ',') || strchr(loan_type, '\n') || strchr(loan_type, '\r')) {
        send_message(sock, "Invalid loan type\n");
        return;
    }

    char path[100];
    snprintf(path, sizeof(path), "%s/loans.csv", DATA_DIR);
    int loan_id = get_next_id_csv(path);
    if (loan_id <= 0) {
        send_message(sock, "Could not allocate loan ID\n");
        return;
    }

    if (bank_transaction_begin() != 0) {
        send_message(sock, "Could not prepare loan journal\n");
        return;
    }

    int fd = open(path, O_WRONLY | O_APPEND);
    if (fd < 0) {
        (void)bank_transaction_rollback();
        send_message(sock, "Error submitting loan\n");
        return;
    }

    char record[256];
    int length = snprintf(record, sizeof(record), "%d,%d,%.2f,%s,%d,pending,unassigned\n",
                          loan_id, cid, amount, loan_type, tenure);
    int write_ok = length > 0 && (size_t)length < sizeof(record);
    size_t offset = 0;
    while (write_ok && offset < (size_t)length) {
        ssize_t written = write(fd, record + offset, (size_t)length - offset);
        if (written < 0) {
            if (errno == EINTR) continue;
            write_ok = 0;
        } else if (written == 0) {
            write_ok = 0;
        } else {
            offset += (size_t)written;
        }
    }
    if (write_ok && fsync(fd) != 0) write_ok = 0;
    if (close(fd) != 0) write_ok = 0;

    if (!write_ok || bank_transaction_commit() != 0) {
        if (bank_transaction_rollback() != 0) {
            send_message(sock, "CRITICAL: loan application rollback failed; stop server and recover journal\n");
            return;
        }
        send_message(sock, "Loan application failed; original records restored\n");
        return;
    }

    snprintf(buf, BUFFER_SIZE, "Loan application successful! Loan ID: %d\n", loan_id);
    send_message(sock, buf);
}

/* Serialize this mutation against every other shared-data writer. */
static void apply_loan(int sock, int cid) {
    int bank_lock = lock_bank_transactions();
    if (bank_lock < 0) {
        send_message(sock, "Could not acquire shared data lock\\n");
        return;
    }
    apply_loan_locked_impl(sock, cid);
    if (unlock_bank_transactions(bank_lock) != 0) {
        /* The operation's result may already have been sent; log the lock error. */
        perror("unlock_bank_transactions");
    }
}


// NEW: Check loan status
static void check_loan_status(int sock, int cid) {
    int bank_lock = lock_bank_transactions();
    if (bank_lock < 0) { send_message(sock, "Could not lock loan records\n"); return; }
    FILE *fp = fopen(DATA_DIR "/loans.csv", "r");
    if (!fp) {
        unlock_bank_transactions(bank_lock);
        send_message(sock, "No loans found\n");
        return;
    }

    char line[300], buffer[400];
    send_message(sock, "\n=== Your Loan Applications ===\n");
    send_message(sock, "Loan ID | Amount   | Type       | Tenure | Status    | Assigned To\n");
    send_message(sock, "---------------------------------------------------------------\n");

    fgets(line, sizeof(line), fp); // header

    int count = 0;
    while (fgets(line, sizeof(line), fp)) {
        int loan_id, customer_id, tenure;
        char loan_type[50], status[20], assigned_emp[50];
        double amount;

        trim_string(line);

        // Parse: loan_id,customer_id,amount,loan_type,tenure,status,assigned_employee
        if (sscanf(line, "%d,%d,%lf,%49[^,],%d,%19[^,],%49[^\n]",
                   &loan_id, &customer_id, &amount, loan_type, &tenure, status, assigned_emp) == 7) {
            trim_string(loan_type);
            trim_string(status);
            trim_string(assigned_emp);

            if (customer_id == cid) {
                snprintf(buffer, 400, "%7d | %8.2f | %-10s | %6d | %-9s | %-12s\n",
                        loan_id, amount, loan_type, tenure, status, assigned_emp);
                send_message(sock, buffer);
                count++;
            }
        }
    }

    if (count == 0) {
        send_message(sock, "No loan applications found\n");
    }

    fclose(fp);
    if (unlock_bank_transactions(bank_lock) != 0) perror("unlock_bank_transactions after loan view");
}

static void change_password_locked_impl(int sock, int cid) {
    char buf[BUFFER_SIZE];

    send_message(sock, "Enter current password: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    char old_pass[50];
    strcpy(old_pass, buf);

    send_message(sock, "Enter new password: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    char new_pass[50];
    strcpy(new_pass, buf);

    char path[100];
    snprintf(path, 100, "%s/customers.csv", DATA_DIR);

    int fd = open(path, O_RDWR);
    if (fd == -1) {
        send_message(sock, "Error opening file\n");
        return;
    }

    if (lock_file(fd, F_WRLCK) == -1) {
        close(fd);
        send_message(sock, "Error acquiring lock\n");
        return;
    }

    FILE *fp = fdopen(dup(fd), "r");
    FILE *tmp = fopen(DATA_DIR "/customers.tmp", "w");

    if (!fp || !tmp) {
        if (fp) fclose(fp);
        if (tmp) fclose(tmp);
        unlock_file(fd);
        close(fd);
        send_message(sock, "Error\n");
        return;
    }

    char line[256];
    int found = 0;

    fgets(line, sizeof(line), fp);
    fprintf(tmp, "id,username,password,balance,active\n");

    while (fgets(line, sizeof(line), fp)) {
        int id, active;
        char user[50], pass[50];
        double balance;

        trim_string(line);

        if (sscanf(line, "%d,%49[^,],%49[^,],%lf,%d", &id, user, pass, &balance, &active) == 5) {
            trim_string(user);
            trim_string(pass);

            if (id == cid) {
                if (strcmp(pass, old_pass) == 0) {
                    strcpy(pass, new_pass);
                    found = 1;
                }
            }
            fprintf(tmp, "%d,%s,%s,%.2f,%d\n", id, user, pass, balance, active);
        }
    }

    fclose(fp);
    fclose(tmp);
    rename(DATA_DIR "/customers.tmp", path);
    unlock_file(fd);
    close(fd);

    send_message(sock, found ? "Password changed successfully\n" : "Incorrect password\n");
}

/* Serialize this mutation against every other shared-data writer. */
static void change_password(int sock, int cid) {
    int bank_lock = lock_bank_transactions();
    if (bank_lock < 0) {
        send_message(sock, "Could not acquire shared data lock\\n");
        return;
    }
    change_password_locked_impl(sock, cid);
    if (unlock_bank_transactions(bank_lock) != 0) {
        /* The operation's result may already have been sent; log the lock error. */
        perror("unlock_bank_transactions");
    }
}


static void add_feedback_locked_impl(int sock, int cid) {
    char buf[BUFFER_SIZE];

    send_message(sock, "Enter feedback message: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;

    char path[100];
    snprintf(path, 100, "%s/feedback.csv", DATA_DIR);

    int feedback_id = get_next_id_csv(path);

    FILE *fp = fopen(path, "a");
    if (!fp) return;

    fprintf(fp, "%d,%d,%s,0\n", feedback_id, cid, buf);
    fclose(fp);

    send_message(sock, "Feedback submitted successfully\n");
}

/* Serialize this mutation against every other shared-data writer. */
static void add_feedback(int sock, int cid) {
    int bank_lock = lock_bank_transactions();
    if (bank_lock < 0) {
        send_message(sock, "Could not acquire shared data lock\\n");
        return;
    }
    add_feedback_locked_impl(sock, cid);
    if (unlock_bank_transactions(bank_lock) != 0) {
        /* The operation's result may already have been sent; log the lock error. */
        perror("unlock_bank_transactions");
    }
}


static void view_transactions(int sock, int cid) {
    int bank_lock = lock_bank_transactions();
    if (bank_lock < 0) { send_message(sock, "Could not lock transaction history\n"); return; }
    FILE *fp = fopen(DATA_DIR "/transactions.csv", "r");
    if (!fp) { unlock_bank_transactions(bank_lock); send_message(sock, "No transactions\n"); return; }

    char line[256], buffer[200];
    send_message(sock, "\n=== Transaction History ===\n");

    fgets(line, sizeof(line), fp);

    int count = 0;
    while (fgets(line, sizeof(line), fp)) {
        int customer_id;
        char type[20], timestamp[50];
        double amount, balance_after;

        trim_string(line);

        if (sscanf(line, "%d,%19[^,],%lf,%lf,%49[^\n]",
                   &customer_id, type, &amount, &balance_after, timestamp) == 5) {
            if (customer_id == cid) {
                snprintf(buffer, 200, "%s: %.2f | Balance: %.2f | %s\n",
                        type, amount, balance_after, timestamp);
                send_message(sock, buffer);
                count++;
            }
        }
    }

    if (count == 0) {
        send_message(sock, "No transactions found\n");
    }

    fclose(fp);
    if (unlock_bank_transactions(bank_lock) != 0) perror("unlock_bank_transactions after transaction history");
}

void handle_customer(int sock, int cid) {
    char buffer[BUFFER_SIZE];

    while (1) {
        send_message(sock,
            "\n=== Customer Menu ===\n"
            "1. View Account Balance\n"
            "2. Deposit Money\n"
            "3. Withdraw Money\n"
            "4. Transfer Funds\n"
            "5. Apply for a Loan\n"
            "6. Check Loan Status\n"
            "7. Change Password\n"
            "8. Add Feedback\n"
            "9. View Transaction History\n"
            "10. Logout\n"
            "Choice: ");

        if (!read_input(sock, buffer, BUFFER_SIZE)) break;
        int choice = atoi(buffer);

        switch (choice) {
            case 1: view_balance(sock, cid); break;
            case 2:
                send_message(sock, "Enter amount: ");
                if (read_input(sock, buffer, BUFFER_SIZE)) {
                    update_balance(sock, cid, atof(buffer), 1);
                }
                break;
            case 3:
                send_message(sock, "Enter amount: ");
                if (read_input(sock, buffer, BUFFER_SIZE)) {
                    update_balance(sock, cid, atof(buffer), 0);
                }
                break;
            case 4: transfer_funds(sock, cid); break;
            case 5: apply_loan(sock, cid); break;
            case 6: check_loan_status(sock, cid); break;
            case 7: change_password(sock, cid); break;
            case 8: add_feedback(sock, cid); break;
            case 9: view_transactions(sock, cid); break;
            case 10: return;
            default: send_message(sock, "Invalid choice\n");
        }
    }
}
