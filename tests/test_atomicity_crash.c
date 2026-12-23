#define _POSIX_C_SOURCE 200809L
#include "common.h"
#include "transaction.h"
#include "utils.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int write_text(const char *path, const char *text) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    size_t len = strlen(text), off = 0;
    while (off < len) {
        ssize_t n = write(fd, text + off, len - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { int saved = errno ? errno : EIO; close(fd); errno = saved; return -1; }
        off += (size_t)n;
    }
    if (close(fd) != 0) return -1;
    return 0;
}

static int equals(const char *path, const char *expected) {
    char actual[2048];
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    size_t n = fread(actual, 1, sizeof(actual) - 1, fp);
    int bad = ferror(fp);
    if (fclose(fp) != 0) bad = 1;
    actual[n] = '\0';
    return !bad && strcmp(actual, expected) == 0;
}

static int setup(void) {
    return write_text(DATA_DIR "/customers.csv",
                      "id,username,password,balance,active\n1,alice,secret,1000.00,1\n") ||
           write_text(DATA_DIR "/transactions.csv",
                      "customer_id,type,amount,balance_after,timestamp\n") ||
           write_text(DATA_DIR "/loans.csv",
                      "loan_id,customer_id,amount,loan_type,tenure,status,assigned_employee\n7,1,200.00,education,2,pending,0\n");
}

int main(void) {
    if (setup() != 0) { perror("atomicity test setup"); return 1; }

    pid_t child = fork();
    if (child < 0) { perror("fork"); return 2; }
    if (child == 0) {
        int lockfd = lock_bank_transactions();
        if (lockfd < 0 || bank_transaction_begin() != 0) _exit(10);

        /* Simulate a multi-file financial operation interrupted before COMMIT. */
        if (write_text(DATA_DIR "/customers.csv",
                       "id,username,password,balance,active\n1,alice,secret,800.00,1\n") != 0 ||
            write_text(DATA_DIR "/transactions.csv",
                       "customer_id,type,amount,balance_after,timestamp\n1,WITHDRAWAL,200.00,800.00,crash-test\n") != 0 ||
            write_text(DATA_DIR "/loans.csv",
                       "loan_id,customer_id,amount,loan_type,tenure,status,assigned_employee\n7,1,200.00,education,2,approved,1\n") != 0) _exit(11);

        /* Deliberately skip commit and rollback: emulate abrupt worker death. */
        _exit(0);
    }

    int status = 0;
    if (waitpid(child, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "crash-injection child failed, status=%d\n", status);
        return 3;
    }

    /* A fresh process performs startup recovery after the crashed worker exits. */
    int lockfd = lock_bank_transactions();
    if (lockfd < 0) { perror("lock before atomicity recovery"); return 4; }
    int recover_rc = bank_transaction_recover();
    int unlock_rc = unlock_bank_transactions(lockfd);
    if (recover_rc != 0 || unlock_rc != 0) { perror("atomicity recovery"); return 5; }

    if (!equals(DATA_DIR "/customers.csv",
                "id,username,password,balance,active\n1,alice,secret,1000.00,1\n") ||
        !equals(DATA_DIR "/transactions.csv",
                "customer_id,type,amount,balance_after,timestamp\n") ||
        !equals(DATA_DIR "/loans.csv",
                "loan_id,customer_id,amount,loan_type,tenure,status,assigned_employee\n7,1,200.00,education,2,pending,0\n")) {
        fprintf(stderr, "ATOMICITY FAIL: recovery left a partial multi-file operation visible\n");
        return 6;
    }

    /* Recovery must be safe to run again after successful cleanup. */
    if (bank_transaction_recover() != 0 ||
        !equals(DATA_DIR "/customers.csv",
                "id,username,password,balance,active\n1,alice,secret,1000.00,1\n") ||
        !equals(DATA_DIR "/transactions.csv",
                "customer_id,type,amount,balance_after,timestamp\n") ||
        !equals(DATA_DIR "/loans.csv",
                "loan_id,customer_id,amount,loan_type,tenure,status,assigned_employee\n7,1,200.00,education,2,pending,0\n")) {
        fprintf(stderr, "ATOMICITY FAIL: repeated recovery changed restored state\n");
        return 7;
    }

    puts("PASS: ATOMICITY — abrupt exit before COMMIT restores customer, ledger, and loan files");
    puts("PASS: ATOMICITY — repeated recovery preserves the restored state");
    return 0;
}
