#include "manager.h"
#include "common.h"
#include "utils.h"
#include "transaction.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>

static void activate_account_locked_impl(int sock) {
    char buf[BUFFER_SIZE];

    send_message(sock, "Enter customer ID: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    int cid = atoi(buf);

    send_message(sock, "Activate (1) or Deactivate (0): ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    int activate = atoi(buf);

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
        int id, active_status;
        char user[50], pass[50];
        double balance;

        trim_string(line);

        if (sscanf(line, "%d,%49[^,],%49[^,],%lf,%d", &id, user, pass, &balance, &active_status) == 5) {
            trim_string(user);
            trim_string(pass);

            if (id == cid) {
                active_status = activate;
                found = 1;
            }
            fprintf(tmp, "%d,%s,%s,%.2f,%d\n", id, user, pass, balance, active_status);
        }
    }

    fclose(fp);
    fclose(tmp);
    rename(temp_path, path);
    unlock_file(fd);
    close(fd);

    send_message(sock, found ? "Account updated\n" : "Account not found\n");
}

/* Serialize this mutation against every other shared-data writer. */
static void activate_account(int sock) {
    int bank_lock = lock_bank_transactions();
    if (bank_lock < 0) {
        send_message(sock, "Could not acquire shared data lock\\n");
        return;
    }
    activate_account_locked_impl(sock);
    if (unlock_bank_transactions(bank_lock) != 0) {
        /* The operation's result may already have been sent; log the lock error. */
        perror("unlock_bank_transactions");
    }
}


static void assign_loan_locked_impl(int sock) {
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
    int loan_id_to_assign = (int)parsed_lid;

    send_message(sock, "Enter employee ID: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    errno = 0;
    long parsed_eid = strtol(buf, &end, 10);
    if (errno || end == buf || *end != '\0' || parsed_eid <= 0 || parsed_eid > INT_MAX) {
        send_message(sock, "Invalid employee ID\n");
        return;
    }
    int employee_id_to_assign = (int)parsed_eid;

    FILE *employees = fopen(DATA_DIR "/employees.csv", "r");
    if (!employees) {
        send_message(sock, "Cannot open employees.csv; assignment cancelled\n");
        return;
    }
    char line[512];
    int employee_exists = 0;
    if (fgets(line, sizeof(line), employees)) {
        while (fgets(line, sizeof(line), employees)) {
            int existing_id;
            if (sscanf(line, "%d,", &existing_id) == 1 && existing_id == employee_id_to_assign) {
                employee_exists = 1;
                break;
            }
        }
    }
    int employee_read_error = ferror(employees);
    if (fclose(employees) != 0) employee_read_error = 1;
    if (employee_read_error || !employee_exists) {
        send_message(sock, employee_read_error
                     ? "Error reading employees; assignment cancelled\n"
                     : "Employee ID does not exist; assignment cancelled\n");
        return;
    }

    if (bank_transaction_begin() != 0) {
        send_message(sock, "Could not prepare loan journal\n");
        return;
    }
    int journal_started = 1;
    char temp_path[] = DATA_DIR "/loans.assign.XXXXXX";
    int temp_fd = -1;
    FILE *input = NULL, *output = NULL;
    int found = 0, failed = 0, already_final = 0;

    input = fopen(DATA_DIR "/loans.csv", "r");
    if (!input) {
        send_message(sock, "Could not read loan records\n");
        goto cleanup_assignment;
    }
    temp_fd = mkstemp(temp_path);
    if (temp_fd < 0) {
        send_message(sock, "Could not create temporary loan file\n");
        goto cleanup_assignment;
    }
    output = fdopen(temp_fd, "w");
    if (!output) {
        close(temp_fd);
        temp_fd = -1;
        send_message(sock, "Could not open temporary loan file\n");
        goto cleanup_assignment;
    }
    temp_fd = -1;

    if (!fgets(line, sizeof(line), input) || fputs(line, output) == EOF) {
        failed = 1;
        goto cleanup_assignment;
    }
    while (fgets(line, sizeof(line), input)) {
        int lid, customer_id, tenure;
        double amount;
        char loan_type[50], status[50], assigned_employee[50];
        if (!strchr(line, '\n') && !feof(input)) { failed = 1; break; }
        trim_string(line);
        if (sscanf(line, "%d,%d,%lf,%49[^,],%d,%49[^,],%49[^\n]",
                   &lid, &customer_id, &amount, loan_type, &tenure,
                   status, assigned_employee) != 7) { failed = 1; break; }
        trim_string(status);
        trim_string(assigned_employee);
        if (lid == loan_id_to_assign) {
            if (strcmp(status, "pending") != 0) {
                already_final = 1;
            } else {
                snprintf(assigned_employee, sizeof(assigned_employee), "%d", employee_id_to_assign);
                found = 1;
            }
        }
        if (fprintf(output, "%d,%d,%.2f,%s,%d,%s,%s\n",
                    lid, customer_id, amount, loan_type, tenure, status, assigned_employee) < 0) {
            failed = 1;
            break;
        }
    }
    if (ferror(input)) failed = 1;
    if (fclose(input) != 0) failed = 1;
    input = NULL;
    if (fflush(output) != 0 || fsync(fileno(output)) != 0) failed = 1;
    if (fclose(output) != 0) failed = 1;
    output = NULL;

    if (failed) {
        send_message(sock, "Error processing loan records; assignment cancelled\n");
        goto cleanup_assignment;
    }
    if (!found) {
        send_message(sock, already_final
                     ? "Only pending loans can be assigned\n"
                     : "Loan not found\n");
        goto cleanup_assignment;
    }
    if (rename(temp_path, DATA_DIR "/loans.csv") != 0) {
        send_message(sock, "Could not save loan assignment\n");
        goto cleanup_assignment;
    }
    int dir_fd = open(DATA_DIR, O_RDONLY | O_DIRECTORY);
    if (dir_fd < 0 || fsync(dir_fd) != 0) {
        if (dir_fd >= 0) close(dir_fd);
        send_message(sock, "Could not persist loan assignment; rolling back\n");
        goto cleanup_assignment;
    }
    if (close(dir_fd) != 0) {
        send_message(sock, "Could not close data directory; rolling back\n");
        goto cleanup_assignment;
    }
    if (bank_transaction_commit() != 0) {
        send_message(sock, "Could not commit loan assignment; attempting rollback\n");
        goto cleanup_assignment;
    }
    journal_started = 0;
    send_message(sock, "Loan assigned successfully\n");

cleanup_assignment:
    if (input) fclose(input);
    if (output) fclose(output);
    if (temp_fd >= 0) close(temp_fd);
    unlink(temp_path);
    if (journal_started && bank_transaction_rollback() != 0)
        send_message(sock, "CRITICAL: loan rollback failed; stop server and recover journal\n");
}

/* Serialize this mutation against every other shared-data writer. */
static void assign_loan(int sock) {
    int bank_lock = lock_bank_transactions();
    if (bank_lock < 0) {
        send_message(sock, "Could not acquire shared data lock\\n");
        return;
    }
    assign_loan_locked_impl(sock);
    if (unlock_bank_transactions(bank_lock) != 0) {
        /* The operation's result may already have been sent; log the lock error. */
        perror("unlock_bank_transactions");
    }
}



static void view_feedback(int sock) {
    FILE *fp = fopen(DATA_DIR "/feedback.csv", "r");
    if (!fp) {
        send_message(sock, "No feedback available\n");
        return;
    }

    char line[300], buffer[400];
    send_message(sock, "\n=== Customer Feedback ===\n");

    fgets(line, sizeof(line), fp);

    int count = 0;
    while (fgets(line, sizeof(line), fp)) {
        int feedback_id, customer_id, reviewed;
        char message[256];

        trim_string(line);

        if (sscanf(line, "%d,%d,%255[^,],%d", &feedback_id, &customer_id, message, &reviewed) == 4) {
            trim_string(message);
            snprintf(buffer, 400, "ID: %d | Customer: %d | Message: %s | Reviewed: %s\n",
                    feedback_id, customer_id, message, reviewed ? "Yes" : "No");
            send_message(sock, buffer);
            count++;
        }
    }

    if (count == 0) {
        send_message(sock, "No feedback available\n");
    }

    fclose(fp);
}

static void change_password_locked_impl(int sock, int mid) {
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
    snprintf(path, 100, "%s/managers.csv", DATA_DIR);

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
    FILE *tmp = fopen(DATA_DIR "/managers.tmp", "w");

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

            if (id == mid) {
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
    rename(DATA_DIR "/managers.tmp", path);
    unlock_file(fd);
    close(fd);

    send_message(sock, found ? "Password changed successfully\n" : "Incorrect password\n");
}

/* Serialize this mutation against every other shared-data writer. */
static void change_password(int sock, int mid) {
    int bank_lock = lock_bank_transactions();
    if (bank_lock < 0) {
        send_message(sock, "Could not acquire shared data lock\\n");
        return;
    }
    change_password_locked_impl(sock, mid);
    if (unlock_bank_transactions(bank_lock) != 0) {
        /* The operation's result may already have been sent; log the lock error. */
        perror("unlock_bank_transactions");
    }
}


void handle_manager(int sock, int mid) {
    char buffer[BUFFER_SIZE];

    while (1) {
        send_message(sock,
            "\n=== Manager Menu ===\n"
            "1. Activate/Deactivate Customer Accounts\n"
            "2. Assign Loan Application Processes to Employees\n"
            "3. Review Customer Feedback\n"
            "4. Change Password\n"
            "5. Logout\n"
            "Choice: ");

        if (!read_input(sock, buffer, BUFFER_SIZE)) break;
        int choice = atoi(buffer);

        switch (choice) {
            case 1: activate_account(sock); break;
            case 2: assign_loan(sock); break;
            case 3: view_feedback(sock); break;
            case 4: change_password(sock, mid); break;
            case 5: return;
            default: send_message(sock, "Invalid choice\n");
        }
    }
}
