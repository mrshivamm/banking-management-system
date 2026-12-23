#define _POSIX_C_SOURCE 200809L
#include "common.h"
#include "transaction.h"
#include "utils.h"
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int write_all(int fd, const char *text) {
    size_t len = strlen(text), off = 0;
    while (off < len) {
        ssize_t n = write(fd, text + off, len - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static int durable_replace(const char *path, const char *text) {
    char tmp[256];
    if (snprintf(tmp, sizeof(tmp), "%s.durable.tmp", path) >= (int)sizeof(tmp)) return -1;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    int rc = write_all(fd, text);
    if (rc == 0 && fsync(fd) != 0) rc = -1;
    int saved = errno;
    if (close(fd) != 0 && rc == 0) { rc = -1; saved = errno; }
    errno = saved;
    if (rc != 0) { unlink(tmp); return -1; }
    if (rename(tmp, path) != 0) { unlink(tmp); return -1; }
    int dirfd = open(DATA_DIR, O_RDONLY | O_DIRECTORY);
    if (dirfd < 0) return -1;
    rc = fsync(dirfd);
    saved = errno;
    if (close(dirfd) != 0 && rc == 0) { rc = -1; saved = errno; }
    errno = saved;
    return rc;
}

static int read_balance(double *balance) {
    FILE *fp = fopen(DATA_DIR "/customers.csv", "r");
    if (!fp) return -1;
    char line[256];
    int ok = 0, id, active;
    char user[50], pass[50];
    double b;
    if (fgets(line, sizeof(line), fp) && fgets(line, sizeof(line), fp) &&
        sscanf(line, "%d,%49[^,],%49[^,],%lf,%d", &id, user, pass, &b, &active) == 5 &&
        id == 1 && isfinite(b)) {
        *balance = b;
        ok = 1;
    }
    if (fclose(fp) != 0) ok = 0;
    return ok ? 0 : -1;
}

static int file_contains(const char *path, const char *needle) {
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    char line[512];
    int found = 0;
    while (fgets(line, sizeof(line), fp)) if (strstr(line, needle)) { found = 1; break; }
    int bad = ferror(fp);
    if (fclose(fp) != 0) bad = 1;
    return found && !bad;
}

int main(void) {
    if (durable_replace(DATA_DIR "/customers.csv",
            "id,username,password,balance,active\n1,test,secret,1000.00,1\n") != 0 ||
        durable_replace(DATA_DIR "/transactions.csv",
            "customer_id,type,amount,balance_after,timestamp\n") != 0 ||
        durable_replace(DATA_DIR "/loans.csv",
            "loan_id,customer_id,amount,loan_type,tenure,status,assigned_employee\n7,1,200.00,education,2,pending,0\n") != 0) {
        perror("durability test setup"); return 1;
    }

    pid_t child = fork();
    if (child < 0) { perror("fork"); return 2; }
    if (child == 0) {
        int lockfd = lock_bank_transactions();
        if (lockfd < 0 || bank_transaction_begin() != 0) _exit(10);
        if (durable_replace(DATA_DIR "/customers.csv",
                "id,username,password,balance,active\n1,test,secret,1250.00,1\n") != 0 ||
            durable_replace(DATA_DIR "/transactions.csv",
                "customer_id,type,amount,balance_after,timestamp\n1,DEPOSIT,250.00,1250.00,test\n") != 0 ||
            durable_replace(DATA_DIR "/loans.csv",
                "loan_id,customer_id,amount,loan_type,tenure,status,assigned_employee\n7,1,200.00,education,2,approved,1\n") != 0 ||
            bank_transaction_commit() != 0) _exit(11);
        if (unlock_bank_transactions(lockfd) != 0) _exit(12);
        _exit(0); /* Simulate cleanly committed operation followed by process exit. */
    }

    int status = 0;
    if (waitpid(child, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "committing child failed, status=%d\n", status); return 3;
    }
    int lockfd = lock_bank_transactions();
    if (lockfd < 0) { perror("lock before restart recovery"); return 4; }
    int recover_rc = bank_transaction_recover();
    int unlock_rc = unlock_bank_transactions(lockfd);
    if (recover_rc != 0 || unlock_rc != 0) { perror("recovery after committed process exit"); return 5; }

    double balance = 0.0;
    if (read_balance(&balance) != 0 || fabs(balance - 1250.0) > 0.001 ||
        !file_contains(DATA_DIR "/transactions.csv", "1,DEPOSIT,250.00,1250.00,test") ||
        !file_contains(DATA_DIR "/loans.csv", "7,1,200.00,education,2,approved,1")) {
        fprintf(stderr, "committed balance/ledger/loan state did not survive process exit and recovery\n");
        return 6;
    }
    puts("PASS: DURABILITY — committed balance, ledger, and loan state survive process exit and recovery");
    puts("NOTE: this verifies process-exit/recovery persistence, not physical power-loss or disk-failure behavior");
    return 0;
}
