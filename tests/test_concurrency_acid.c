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

#define WORKERS 8
#define OPS_PER_WORKER 25
#define INITIAL_BALANCE 1000.0

static int write_all(int fd, const char *p, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, p + off, n - off);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        if (w == 0) { errno = EIO; return -1; }
        off += (size_t)w;
    }
    return 0;
}

static int durable_write(const char *path, const char *data) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    int rc = write_all(fd, data, strlen(data));
    if (rc == 0 && fsync(fd) != 0) rc = -1;
    int saved = errno;
    if (close(fd) != 0 && rc == 0) { rc = -1; saved = errno; }
    errno = saved;
    return rc;
}

static int read_balance(double *balance) {
    FILE *fp = fopen(DATA_DIR "/customers.csv", "r");
    if (!fp) return -1;
    char line[256];
    int ok = 0;
    if (fgets(line, sizeof(line), fp) && fgets(line, sizeof(line), fp)) {
        int id, active;
        char user[50], pass[50];
        double b;
        if (sscanf(line, "%d,%49[^,],%49[^,],%lf,%d", &id, user, pass, &b, &active) == 5 &&
            id == 1 && isfinite(b) && b >= 0.0) {
            *balance = b;
            ok = 1;
        }
    }
    if (fclose(fp) != 0) ok = 0;
    return ok ? 0 : -1;
}

/* Integration-style exercise of the same lock + journal protocol used by
 * financial handlers. This intentionally uses a small test transaction. */
static int deposit_one_unit(void) {
    int lockfd = lock_bank_transactions();
    if (lockfd < 0) return -1;
    if (bank_transaction_begin() != 0) { unlock_bank_transactions(lockfd); return -1; }

    double balance = 0.0;
    if (read_balance(&balance) != 0 || balance > 1e15 - 1.0) goto rollback;
    balance += 1.0;

    char temp[] = DATA_DIR "/customers.test.XXXXXX";
    int fd = mkstemp(temp);
    if (fd < 0) goto rollback;
    char row[256];
    int len = snprintf(row, sizeof(row), "id,username,password,balance,active\n1,test,secret,%.2f,1\n", balance);
    int write_rc = len > 0 && (size_t)len < sizeof(row) ? write_all(fd, row, (size_t)len) : -1;
    if (write_rc == 0 && fsync(fd) != 0) write_rc = -1;
    if (close(fd) != 0) write_rc = -1;
    if (write_rc != 0 || rename(temp, DATA_DIR "/customers.csv") != 0) {
        unlink(temp);
        goto rollback;
    }

    int logfd = open(DATA_DIR "/transactions.csv", O_WRONLY | O_APPEND);
    if (logfd < 0) goto rollback;
    char logrow[128];
    len = snprintf(logrow, sizeof(logrow), "1,DEPOSIT,1.00,%.2f,test\n", balance);
    write_rc = len > 0 && (size_t)len < sizeof(logrow) ? write_all(logfd, logrow, (size_t)len) : -1;
    if (write_rc == 0 && fsync(logfd) != 0) write_rc = -1;
    if (close(logfd) != 0) write_rc = -1;
    if (write_rc != 0 || bank_transaction_commit() != 0) goto rollback;
    return unlock_bank_transactions(lockfd) == 0 ? 0 : -1;

rollback:
    {
        int saved = errno;
        int rollback_rc = bank_transaction_rollback();
        int unlock_rc = unlock_bank_transactions(lockfd);
        errno = saved;
        return rollback_rc == 0 && unlock_rc == 0 ? -1 : -1;
    }
}

static int read_ledger_totals(int *count, double *amount_total) {
    FILE *fp = fopen(DATA_DIR "/transactions.csv", "r");
    if (!fp) return -1;
    char line[512];
    int rows = 0;
    double total = 0.0;
    if (!fgets(line, sizeof(line), fp)) { fclose(fp); return -1; }
    while (fgets(line, sizeof(line), fp)) {
        int customer_id;
        char type[40];
        double amount, balance_after;
        char actor[80];
        if (sscanf(line, "%d,%39[^,],%lf,%lf,%79[^\n]", &customer_id,
                   type, &amount, &balance_after, actor) != 5 ||
            !isfinite(amount) || amount <= 0.0 || !isfinite(balance_after)) {
            fprintf(stderr, "Malformed or invalid ledger row: %s", line);
            fclose(fp);
            return -1;
        }
        total += amount;
        rows++;
    }
    int bad = ferror(fp);
    if (fclose(fp) != 0) bad = 1;
    if (bad) return -1;
    *count = rows;
    *amount_total = total;
    return 0;
}

static int assert_balance_and_ledger(double expected_balance, int expected_rows) {
    double balance, ledger_total;
    int rows;
    if (read_balance(&balance) != 0 || read_ledger_totals(&rows, &ledger_total) != 0) return -1;
    if (fabs(balance - expected_balance) > 0.001 || rows != expected_rows ||
        fabs((INITIAL_BALANCE + ledger_total) - balance) > 0.001) {
        fprintf(stderr, "Consistency failure: expected balance %.2f and %d ledger rows; "
                "got balance %.2f, %d rows, ledger amount total %.2f\n",
                expected_balance, expected_rows, balance, rows, ledger_total);
        return -1;
    }
    return 0;
}

int main(void) {
    if (durable_write(DATA_DIR "/customers.csv",
                      "id,username,password,balance,active\n1,test,secret,1000.00,1\n") != 0 ||
        durable_write(DATA_DIR "/transactions.csv",
                      "customer_id,type,amount,balance_after,timestamp\n") != 0 ||
        durable_write(DATA_DIR "/loans.csv",
                      "loan_id,customer_id,amount,loan_type,tenure,status,assigned_employee\n") != 0) {
        perror("test setup"); return 1;
    }

    pid_t children[WORKERS];
    for (int i = 0; i < WORKERS; i++) {
        pid_t pid = fork();
        if (pid < 0) { perror("fork"); return 2; }
        if (pid == 0) {
            for (int j = 0; j < OPS_PER_WORKER; j++) {
                if (deposit_one_unit() != 0) _exit(10);
            }
            _exit(0);
        }
        children[i] = pid;
    }
    for (int i = 0; i < WORKERS; i++) {
        int status = 0;
        if (waitpid(children[i], &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            fprintf(stderr, "worker %d failed (status=%d)\n", i, status); return 3;
        }
    }

    const double expected = INITIAL_BALANCE + (double)(WORKERS * OPS_PER_WORKER);
    const int expected_rows = WORKERS * OPS_PER_WORKER;
    if (assert_balance_and_ledger(expected, expected_rows) != 0) return 4;
    puts("PASS: ISOLATION — 8 processes completed 200 locked deposits without lost updates");
    puts("PASS: CONSISTENCY — final balance, ledger row count, and ledger amount total agree");

    /* Simulate a process crash after PREPARED and a partial file mutation. */
    pid_t crash_child = fork();
    if (crash_child < 0) { perror("fork crash simulation"); return 5; }
    if (crash_child == 0) {
        int lockfd = lock_bank_transactions();
        if (lockfd < 0 || bank_transaction_begin() != 0) _exit(20);
        if (durable_write(DATA_DIR "/customers.csv",
                          "id,username,password,balance,active\n1,test,secret,0.00,1\n") != 0) _exit(21);
        _exit(0); /* OS releases the lock as if the server process died. */
    }
    int crash_status = 0;
    if (waitpid(crash_child, &crash_status, 0) < 0 || !WIFEXITED(crash_status) || WEXITSTATUS(crash_status) != 0) {
        fprintf(stderr, "crash simulation child failed\n"); return 6;
    }
    int lockfd = lock_bank_transactions();
    if (lockfd < 0) { perror("lock for recovery"); return 7; }
    int recovery_rc = bank_transaction_recover();
    int unlock_rc = unlock_bank_transactions(lockfd);
    if (recovery_rc != 0 || unlock_rc != 0) { perror("crash recovery"); return 8; }
    if (assert_balance_and_ledger(expected, expected_rows) != 0) return 9;
    puts("PASS: CRASH RECOVERY — PREPARED transaction restored balance and ledger after child exit");
    return 0;
}
