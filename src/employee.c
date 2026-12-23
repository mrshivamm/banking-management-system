#include "employee.h"
#include "common.h"
#include "utils.h"
#include "transaction.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <math.h>
#include <errno.h>
#include <limits.h>


static int append_account_opening_transaction(int customer_id, double amount) {
    int fd = open(DATA_DIR "/transactions.csv", O_WRONLY | O_APPEND);
    if (fd < 0) return -1;
    time_t now = time(NULL);
    struct tm tm_now;
    char timestamp[50];
    if (localtime_r(&now, &tm_now) == NULL ||
        strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", &tm_now) == 0) {
        close(fd); errno = EIO; return -1;
    }
    char record[256];
    int len = snprintf(record, sizeof(record), "%d,ACCOUNT_OPENING,%.2f,%.2f,%s\n",
                       customer_id, amount, amount, timestamp);
    if (len < 0 || (size_t)len >= sizeof(record)) { close(fd); errno = EOVERFLOW; return -1; }
    size_t off = 0;
    while (off < (size_t)len) {
        ssize_t n = write(fd, record + off, (size_t)len - off);
        if (n < 0) { if (errno == EINTR) continue; int e=errno; close(fd); errno=e; return -1; }
        if (n == 0) { close(fd); errno=EIO; return -1; }
        off += (size_t)n;
    }
    int rc = fsync(fd);
    int saved = errno;
    if (close(fd) != 0 && rc == 0) { rc = -1; saved = errno; }
    errno = saved;
    return rc;
}

static void add_customer_locked_impl(int sock) {
    char buf[BUFFER_SIZE];
    char path[100];
    snprintf(path, sizeof(path), "%s/customers.csv", DATA_DIR);

    send_message(sock, "Enter username: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (buf[0] == '\0' || strlen(buf) >= 50 || strchr(buf, ',') ||
        strchr(buf, '\n') || strchr(buf, '\r')) {
        send_message(sock, "Invalid username\n"); return;
    }
    char username[50];
    memcpy(username, buf, strlen(buf) + 1);

    send_message(sock, "Enter password: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (buf[0] == '\0' || strlen(buf) >= 50 || strchr(buf, ',') ||
        strchr(buf, '\n') || strchr(buf, '\r')) {
        send_message(sock, "Invalid password\n"); return;
    }
    char password[50];
    memcpy(password, buf, strlen(buf) + 1);

    send_message(sock, "Initial balance: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    errno = 0;
    char *end = NULL;
    double balance = strtod(buf, &end);
    while (end && (*end == ' ' || *end == '\t')) end++;
    if (errno == ERANGE || end == buf || !end || *end != '\0' ||
        !isfinite(balance) || balance < 0.0 || balance > 1e15) {
        send_message(sock, "Invalid initial balance\n"); return;
    }

    int new_id = get_next_id_csv(path);
    if (new_id <= 0) { send_message(sock, "Could not allocate customer ID\n"); return; }
    if (bank_transaction_begin() != 0) {
        send_message(sock, "Could not prepare account-opening journal\n"); return;
    }

    int fd = open(path, O_WRONLY | O_APPEND);
    if (fd < 0) {
        int recovered = bank_transaction_rollback();
        send_message(sock, recovered == 0 ? "Could not open customer file; no changes committed\n"
                                          : "CRITICAL: account-opening rollback failed\n");
        return;
    }
    char row[256];
    int len = snprintf(row, sizeof(row), "%d,%s,%s,%.2f,1\n",
                       new_id, username, password, balance);
    int ok = len > 0 && (size_t)len < sizeof(row);
    size_t off = 0;
    while (ok && off < (size_t)len) {
        ssize_t n = write(fd, row + off, (size_t)len - off);
        if (n < 0) { if (errno == EINTR) continue; ok = 0; }
        else if (n == 0) ok = 0;
        else off += (size_t)n;
    }
    if (ok && fsync(fd) != 0) ok = 0;
    if (close(fd) != 0) ok = 0;

    if (ok && balance > 0.0 && append_account_opening_transaction(new_id, balance) != 0)
        ok = 0;
    if (!ok || bank_transaction_commit() != 0) {
        int rollback_ok = bank_transaction_rollback() == 0;
        send_message(sock, rollback_ok
            ? "Account creation failed; original records restored\n"
            : "CRITICAL: account-opening rollback failed; stop server and recover journal\n");
        return;
    }

    snprintf(buf, BUFFER_SIZE, "Customer created! ID: %d\n", new_id);
    send_message(sock, buf);
}

/* Serialize this mutation against every other shared-data writer. */
static void add_customer(int sock) {
    int bank_lock = lock_bank_transactions();
    if (bank_lock < 0) {
        send_message(sock, "Could not acquire shared data lock\\n");
        return;
    }
    add_customer_locked_impl(sock);
    if (unlock_bank_transactions(bank_lock) != 0) {
        /* The operation's result may already have been sent; log the lock error. */
        perror("unlock_bank_transactions");
    }
}


static void modify_customer_locked_impl(int sock) {
    char buf[BUFFER_SIZE];

    send_message(sock, "Enter customer ID: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    int cid = atoi(buf);

    char path[100], temp_path[100];
    snprintf(path, 100, "%s/customers.csv", DATA_DIR);
    snprintf(temp_path, 100, "%s/customers.tmp", DATA_DIR);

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
    FILE *tmp = fopen(temp_path, "w");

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
                found = 1;

                send_message(sock, "New username (- to skip): ");
                if (read_input(sock, buf, BUFFER_SIZE) && buf[0] != '-') {
                    strcpy(user, buf);
                }

                send_message(sock, "New password (- to skip): ");
                if (read_input(sock, buf, BUFFER_SIZE) && buf[0] != '-') {
                    strcpy(pass, buf);
                }
            }
            fprintf(tmp, "%d,%s,%s,%.2f,%d\n", id, user, pass, balance, active);
        }
    }

    fclose(fp);
    fclose(tmp);
    rename(temp_path, path);
    unlock_file(fd);
    close(fd);

    send_message(sock, found ? "Customer updated\n" : "Customer not found\n");
}

/* Serialize this mutation against every other shared-data writer. */
static void modify_customer(int sock) {
    int bank_lock = lock_bank_transactions();
    if (bank_lock < 0) {
        send_message(sock, "Could not acquire shared data lock\\n");
        return;
    }
    modify_customer_locked_impl(sock);
    if (unlock_bank_transactions(bank_lock) != 0) {
        /* The operation's result may already have been sent; log the lock error. */
        perror("unlock_bank_transactions");
    }
}


static void view_assigned_loans(int sock, int eid) {
    char path[100];
    snprintf(path, 100, "%s/loans.csv", DATA_DIR);

    FILE *fp = fopen(path, "r");
    if (!fp) {
        send_message(sock, "No loans\n");
        return;
    }

    char line[300], buffer[400];
    send_message(sock, "\n=== Assigned Loans ===\n");

    fgets(line, sizeof(line), fp);  // Skip header

    int count = 0;
    while (fgets(line, sizeof(line), fp)) {
        int loan_id, customer_id, tenure;
        char loan_type[50], status[50], assigned_employee[50];
        double amount;

        trim_string(line);

        // Parse: loan_id,customer_id,amount,loan_type,tenure,status,assigned_employee
        if (sscanf(line, "%d,%d,%lf,%49[^,],%d,%49[^,],%49[^\n]",
                   &loan_id, &customer_id, &amount, loan_type, &tenure, status, assigned_employee) == 7) {
            trim_string(loan_type);
            trim_string(status);
            trim_string(assigned_employee);

            // Check if assigned to this employee
            char emp_id_str[20];
            snprintf(emp_id_str, 20, "%d", eid);

            if (strcmp(assigned_employee, emp_id_str) == 0) {
                snprintf(buffer, 400,
                        "Loan ID: %d | Customer: %d | Amount: %.2f | Type: %s | Tenure: %dy | Status: %s\n",
                        loan_id, customer_id, amount, loan_type, tenure, status);
                send_message(sock, buffer);
                count++;
            }
                   }
    }

    if (count == 0) {
        send_message(sock, "No loans assigned to you\n");
    }

    fclose(fp);
}

static int append_loan_transaction(int customer_id, double amount, double balance_after) {
    int fd = open(DATA_DIR "/transactions.csv", O_WRONLY | O_APPEND);
    if (fd < 0) return -1;

    time_t now = time(NULL);
    struct tm tm_now;
    char timestamp[50];
    if (localtime_r(&now, &tm_now) == NULL ||
        strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", &tm_now) == 0) {
        close(fd);
        errno = EIO;
        return -1;
    }

    char record[256];
    int len = snprintf(record, sizeof(record), "%d,LOAN_CREDIT,%.2f,%.2f,%s\n",
                       customer_id, amount, balance_after, timestamp);
    if (len < 0 || (size_t)len >= sizeof(record)) {
        close(fd);
        errno = EOVERFLOW;
        return -1;
    }

    size_t off = 0;
    while (off < (size_t)len) {
        ssize_t n = write(fd, record + off, (size_t)len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (n == 0) {
            close(fd);
            errno = EIO;
            return -1;
        }
        off += (size_t)n;
    }

    int rc = fsync(fd);
    int saved = errno;
    if (close(fd) != 0 && rc == 0) { rc = -1; saved = errno; }
    errno = saved;
    return rc;
}

static int write_loan_customer_balance(int customer_id, double amount,
                                       double *balance_after) {
    char source_path[256];
    char temp_path[] = DATA_DIR "/customers.loan.XXXXXX";
    snprintf(source_path, sizeof(source_path), "%s/customers.csv", DATA_DIR);

    int source_fd = open(source_path, O_RDONLY);
    if (source_fd < 0) return -1;
    FILE *source = fdopen(source_fd, "r");
    if (!source) { close(source_fd); return -1; }

    int temp_fd = mkstemp(temp_path);
    if (temp_fd < 0) { fclose(source); return -1; }
    FILE *temp = fdopen(temp_fd, "w");
    if (!temp) {
        close(temp_fd);
        unlink(temp_path);
        fclose(source);
        return -1;
    }

    char line[512];
    int found = 0, failed = 0;
    if (!fgets(line, sizeof(line), source) || fputs(line, temp) == EOF)
        failed = 1;

    while (!failed && fgets(line, sizeof(line), source)) {
        int id, active;
        char username[50], password[50];
        double balance;
        if (!strchr(line, '\n') && !feof(source)) { failed = 1; break; }
        trim_string(line);
        if (sscanf(line, "%d,%49[^,],%49[^,],%lf,%d",
                   &id, username, password, &balance, &active) != 5 ||
            !isfinite(balance) || balance < 0.0) {
            failed = 1;
            break;
        }
        if (id == customer_id) {
            if (found || !active || amount > 1e15 - balance) {
                failed = 1;
                break;
            }
            found = 1;
            balance += amount;
            *balance_after = balance;
        }
        if (fprintf(temp, "%d,%s,%s,%.2f,%d\n",
                    id, username, password, balance, active) < 0) failed = 1;
    }
    if (ferror(source)) failed = 1;
    if (fclose(source) != 0) failed = 1;
    if (fflush(temp) != 0 || fsync(fileno(temp)) != 0) failed = 1;
    if (fclose(temp) != 0) failed = 1;

    if (failed || !found) {
        unlink(temp_path);
        if (!failed) errno = ENOENT;
        return -1;
    }
    if (rename(temp_path, source_path) != 0) {
        int saved = errno;
        unlink(temp_path);
        errno = saved;
        return -1;
    }
    int dir_fd = open(DATA_DIR, O_RDONLY | O_DIRECTORY);
    if (dir_fd < 0) return -1;
    int rc = fsync(dir_fd);
    int saved = errno;
    if (close(dir_fd) != 0 && rc == 0) { rc = -1; saved = errno; }
    errno = saved;
    return rc;
}

static void process_loan(int sock, int eid) {
    char buf[BUFFER_SIZE];
    send_message(sock, "Enter loan ID: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    char *end = NULL;
    errno = 0;
    long parsed_lid = strtol(buf, &end, 10);
    if (errno || end == buf || *end != '\0' || parsed_lid <= 0 || parsed_lid > INT_MAX) {
        send_message(sock, "Invalid loan ID\n");
        return;
    }
    int lid = (int)parsed_lid;

    send_message(sock, "Approve (1) or Reject (0): ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (strcmp(buf, "0") != 0 && strcmp(buf, "1") != 0) {
        send_message(sock, "Invalid decision. Enter 1 to approve or 0 to reject.\n");
        return;
    }
    int approve = strcmp(buf, "1") == 0;

    int bank_lock = lock_bank_transactions();
    if (bank_lock < 0) {
        send_message(sock, "Could not lock financial records\n");
        return;
    }
    int journal_started = 0;
    int result_ok = 0;
    char response[BUFFER_SIZE] = "Loan processing failed; no changes were committed\n";
    char loans_temp[] = DATA_DIR "/loans.decision.XXXXXX";
    int loans_temp_fd = -1;
    FILE *loans_in = NULL, *loans_out = NULL;
    int loan_found = 0, already_processed = 0;
    int customer_id = -1;
    double loan_amount = 0.0;

    if (bank_transaction_begin() != 0) {
        snprintf(response, sizeof(response), "Could not prepare transaction journal\n");
        goto done;
    }
    journal_started = 1;

    loans_in = fopen(DATA_DIR "/loans.csv", "r");
    if (!loans_in) {
        snprintf(response, sizeof(response), "Could not read loan records\n");
        goto done;
    }
    loans_temp_fd = mkstemp(loans_temp);
    if (loans_temp_fd < 0) {
        snprintf(response, sizeof(response), "Could not create loan workspace\n");
        goto done;
    }
    loans_out = fdopen(loans_temp_fd, "w");
    if (!loans_out) {
        close(loans_temp_fd);
        loans_temp_fd = -1;
        snprintf(response, sizeof(response), "Could not open loan workspace\n");
        goto done;
    }
    loans_temp_fd = -1;

    char line[512];
    if (!fgets(line, sizeof(line), loans_in) || fputs(line, loans_out) == EOF) {
        snprintf(response, sizeof(response), "Invalid loan file header\n");
        goto done;
    }
    while (fgets(line, sizeof(line), loans_in)) {
        int loan_id, cid, tenure;
        char loan_type[50], status[50], assigned_employee[50];
        double amount;
        if (!strchr(line, '\n') && !feof(loans_in)) {
            snprintf(response, sizeof(response), "Loan record is too long\n");
            goto done;
        }
        trim_string(line);
        if (sscanf(line, "%d,%d,%lf,%49[^,],%d,%49[^,],%49[^\n]",
                   &loan_id, &cid, &amount, loan_type, &tenure,
                   status, assigned_employee) != 7 || !isfinite(amount) || amount <= 0) {
            snprintf(response, sizeof(response), "Invalid loan record; operation cancelled\n");
            goto done;
        }
        trim_string(status);
        trim_string(assigned_employee);
        if (loan_id == lid) {
            char employee_id[32];
            snprintf(employee_id, sizeof(employee_id), "%d", eid);
            if (strcmp(assigned_employee, employee_id) != 0) {
                snprintf(response, sizeof(response), "Loan not found or not assigned to you\n");
                goto done;
            }
            if (strcmp(status, "pending") != 0) {
                already_processed = 1;
            } else {
                loan_found = 1;
                customer_id = cid;
                loan_amount = amount;
                snprintf(status, sizeof(status), "%s", approve ? "approved" : "rejected");
            }
        }
        if (fprintf(loans_out, "%d,%d,%.2f,%s,%d,%s,%s\n",
                    loan_id, cid, amount, loan_type, tenure, status, assigned_employee) < 0) {
            snprintf(response, sizeof(response), "Could not write loan decision\n");
            goto done;
        }
    }
    if (ferror(loans_in)) {
        snprintf(response, sizeof(response), "Error reading loan records\n");
        goto done;
    }
    if (fclose(loans_in) != 0) {
        loans_in = NULL;
        snprintf(response, sizeof(response), "Error closing loan records\n");
        goto done;
    }
    loans_in = NULL;
    int loan_write_failed = 0;
    if (fflush(loans_out) != 0 || fsync(fileno(loans_out)) != 0)
        loan_write_failed = 1;
    if (fclose(loans_out) != 0)
        loan_write_failed = 1;
    loans_out = NULL;
    if (loan_write_failed) {
        snprintf(response, sizeof(response), "Could not persist loan decision\n");
        goto done;
    }

    if (!loan_found) {
        snprintf(response, sizeof(response), "%s\n",
                 already_processed ? "Loan has already been processed" : "Loan not found");
        goto done;
    }
    if (rename(loans_temp, DATA_DIR "/loans.csv") != 0) {
        snprintf(response, sizeof(response), "Could not save loan decision\n");
        goto done;
    }
    if (approve) {
        double balance_after = 0.0;
        if (write_loan_customer_balance(customer_id, loan_amount, &balance_after) != 0) {
            snprintf(response, sizeof(response), "Could not credit customer; rolling back loan\n");
            goto done;
        }
        if (append_loan_transaction(customer_id, loan_amount, balance_after) != 0) {
            snprintf(response, sizeof(response), "Could not persist loan ledger; rolling back loan\n");
            goto done;
        }
    }
    if (bank_transaction_commit() != 0) {
        snprintf(response, sizeof(response), "Could not commit loan transaction; attempting recovery\n");
        goto done;
    }
    journal_started = 0;
    result_ok = 1;
    snprintf(response, sizeof(response), approve
             ? "Loan approved and credited successfully\n"
             : "Loan rejected successfully\n");

done:
    if (loans_in) fclose(loans_in);
    if (loans_out) fclose(loans_out);
    if (loans_temp_fd >= 0) close(loans_temp_fd);
    unlink(loans_temp);
    if (journal_started && bank_transaction_rollback() != 0) {
        snprintf(response, sizeof(response),
                 "CRITICAL: loan rollback failed; stop server and recover journal before further use\n");
    }
    if (unlock_bank_transactions(bank_lock) != 0) {
        perror("unlock_bank_transactions");
        if (result_ok) snprintf(response, sizeof(response),
                                "Loan committed, but lock release reported an error; inspect server logs\n");
    }
    send_message(sock, response);
}


static void view_customer_transactions(int sock) {
    char buf[BUFFER_SIZE];

    send_message(sock, "Enter customer ID: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    int cid = atoi(buf);

    int bank_lock = lock_bank_transactions();
    if (bank_lock < 0) { send_message(sock, "Could not lock transaction history\n"); return; }
    FILE *fp = fopen(DATA_DIR "/transactions.csv", "r");
    if (!fp) {
        unlock_bank_transactions(bank_lock);
        send_message(sock, "No transactions\n");
        return;
    }

    char line[256], buffer[200];
    send_message(sock, "\n=== Customer Transaction History (Passbook) ===\n");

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
        send_message(sock, "No transactions found for this customer\n");
    }

    fclose(fp);
    if (unlock_bank_transactions(bank_lock) != 0) perror("unlock_bank_transactions after employee transaction view");
}

static void change_password_locked_impl(int sock, int eid) {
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
    snprintf(path, 100, "%s/employees.csv", DATA_DIR);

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
    FILE *tmp = fopen(DATA_DIR "/employees.tmp", "w");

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
    fprintf(tmp, "id,username,password\n");

    while (fgets(line, sizeof(line), fp)) {
        int id;
        char user[50], pass[50];

        trim_string(line);

        if (sscanf(line, "%d,%49[^,],%49[^\n]", &id, user, pass) == 3) {
            trim_string(user);
            trim_string(pass);

            if (id == eid) {
                if (strcmp(pass, old_pass) == 0) {
                    strcpy(pass, new_pass);
                    found = 1;
                }
            }
            fprintf(tmp, "%d,%s,%s\n", id, user, pass);
        }
    }

    fclose(fp);
    fclose(tmp);
    rename(DATA_DIR "/employees.tmp", path);
    unlock_file(fd);
    close(fd);

    send_message(sock, found ? "Password changed successfully\n" : "Incorrect password\n");
}

/* Serialize this mutation against every other shared-data writer. */
static void change_password(int sock, int eid) {
    int bank_lock = lock_bank_transactions();
    if (bank_lock < 0) {
        send_message(sock, "Could not acquire shared data lock\\n");
        return;
    }
    change_password_locked_impl(sock, eid);
    if (unlock_bank_transactions(bank_lock) != 0) {
        /* The operation's result may already have been sent; log the lock error. */
        perror("unlock_bank_transactions");
    }
}


void handle_employee(int sock, int eid) {
    char buffer[BUFFER_SIZE];

    while (1) {
        send_message(sock,
            "\n=== Employee Menu ===\n"
            "1. Add New Customer\n"
            "2. Modify Customer Details\n"
            "3. Process Loan Applications\n"
            "4. View Assigned Loan Applications\n"
            "5. View Customer Transactions (Passbook)\n"
            "6. Change Password\n"
            "7. Logout\n"
            "Choice: ");

        if (!read_input(sock, buffer, BUFFER_SIZE)) break;
        int choice = atoi(buffer);

        switch (choice) {
            case 1: add_customer(sock); break;
            case 2: modify_customer(sock); break;
            case 3: process_loan(sock, eid); break;
            case 4: view_assigned_loans(sock, eid); break;
            case 5: view_customer_transactions(sock); break;
            case 6: change_password(sock, eid); break;
            case 7: return;
            default: send_message(sock, "Invalid choice\n");
        }
    }
}
