#define _POSIX_C_SOURCE 200809L
#include "transaction.h"
#include "common.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define JOURNAL_STATE DATA_DIR "/bank_txn.state"
#define JOURNAL_STATE_TMP DATA_DIR "/bank_txn.state.tmp"
#define CUSTOMERS_FILE DATA_DIR "/customers.csv"
#define TRANSACTIONS_FILE DATA_DIR "/transactions.csv"
#define LOANS_FILE DATA_DIR "/loans.csv"
#define CUSTOMERS_BACKUP DATA_DIR "/bank_txn.customers.bak"
#define TRANSACTIONS_BACKUP DATA_DIR "/bank_txn.transactions.bak"
#define LOANS_BACKUP DATA_DIR "/bank_txn.loans.bak"

static int sync_data_dir(void) {
    int fd = open(DATA_DIR, O_RDONLY | O_DIRECTORY);
    if (fd < 0) return -1;
    int rc = fsync(fd);
    int saved = errno;
    if (close(fd) != 0 && rc == 0) { rc = -1; saved = errno; }
    errno = saved;
    return rc;
}

static int copy_stream(int in, int out) {
    char buf[8192];
    for (;;) {
        ssize_t n = read(in, buf, sizeof(buf));
        if (n == 0) return 0;
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w < 0) { if (errno == EINTR) continue; return -1; }
            if (w == 0) { errno = EIO; return -1; }
            off += w;
        }
    }
}

static int copy_file_durable(const char *src, const char *dst, mode_t mode) {
    int in = open(src, O_RDONLY);
    if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (out < 0) { int e = errno; close(in); errno = e; return -1; }
    int rc = copy_stream(in, out);
    if (rc == 0 && fsync(out) != 0) rc = -1;
    int saved = errno;
    if (close(in) != 0 && rc == 0) { rc = -1; saved = errno; }
    if (close(out) != 0 && rc == 0) { rc = -1; saved = errno; }
    errno = saved;
    return rc;
}

static int write_state(const char *state) {
    int fd = open(JOURNAL_STATE_TMP, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    size_t len = strlen(state);
    ssize_t n = write(fd, state, len);
    int rc = (n == (ssize_t)len && fsync(fd) == 0) ? 0 : -1;
    int saved = errno;
    if (close(fd) != 0 && rc == 0) { rc = -1; saved = errno; }
    errno = saved;
    if (rc != 0) { unlink(JOURNAL_STATE_TMP); return -1; }
    if (rename(JOURNAL_STATE_TMP, JOURNAL_STATE) != 0) return -1;
    return sync_data_dir();
}

/* Restore by copying to a fresh file and renaming; keep backups for repeatable recovery. */
static int restore_one(const char *backup, const char *target, const char *temp) {
    if (copy_file_durable(backup, temp, 0600) != 0) return -1;
    if (rename(temp, target) != 0) { unlink(temp); return -1; }
    return sync_data_dir();
}

static int restore_prepared(void) {
    if (restore_one(CUSTOMERS_BACKUP, CUSTOMERS_FILE,
                    DATA_DIR "/bank_txn.customers.restore") != 0) return -1;
    if (restore_one(TRANSACTIONS_BACKUP, TRANSACTIONS_FILE,
                    DATA_DIR "/bank_txn.transactions.restore") != 0) return -1;
    if (restore_one(LOANS_BACKUP, LOANS_FILE,
                    DATA_DIR "/bank_txn.loans.restore") != 0) return -1;
    return 0;
}

static void remove_journal_files(void) {
    unlink(JOURNAL_STATE);
    unlink(JOURNAL_STATE_TMP);
    unlink(CUSTOMERS_BACKUP);
    unlink(TRANSACTIONS_BACKUP);
    unlink(LOANS_BACKUP);
    unlink(DATA_DIR "/bank_txn.customers.restore");
    unlink(DATA_DIR "/bank_txn.transactions.restore");
    unlink(DATA_DIR "/bank_txn.loans.restore");
    (void)sync_data_dir();
}

int bank_transaction_begin(void) {
    /* A stale PREPARED journal must be recovered, never overwritten. */
    if (access(JOURNAL_STATE, F_OK) == 0) { errno = EBUSY; return -1; }

    /* If a crash occurred before PREPARED was installed, no data was modified. */
    unlink(JOURNAL_STATE_TMP);
    unlink(CUSTOMERS_BACKUP);
    unlink(TRANSACTIONS_BACKUP);
    unlink(LOANS_BACKUP);

    if (copy_file_durable(CUSTOMERS_FILE, CUSTOMERS_BACKUP, 0600) != 0)
        goto fail;
    if (copy_file_durable(TRANSACTIONS_FILE, TRANSACTIONS_BACKUP, 0600) != 0)
        goto fail;
    if (copy_file_durable(LOANS_FILE, LOANS_BACKUP, 0600) != 0)
        goto fail;
    if (sync_data_dir() != 0) goto fail;
    if (write_state("PREPARED\n") != 0) goto fail;
    return 0;

fail:
    {
        int saved = errno;
        unlink(JOURNAL_STATE_TMP);
        /* Do not remove backups if PREPARED may already be durable. */
        if (access(JOURNAL_STATE, F_OK) != 0) {
            unlink(CUSTOMERS_BACKUP);
            unlink(TRANSACTIONS_BACKUP);
            unlink(LOANS_BACKUP);
            (void)sync_data_dir();
        }
        errno = saved;
        return -1;
    }
}

int bank_transaction_commit(void) {
    /* COMMITTED is durable before the journal/backups are deleted. */
    if (write_state("COMMITTED\n") != 0) return -1;
    remove_journal_files();
    return 0;
}

int bank_transaction_rollback(void) {
    FILE *fp = fopen(JOURNAL_STATE, "r");
    if (fp) {
        char state[32] = {0};
        int read_ok = fgets(state, sizeof(state), fp) != NULL;
        int close_ok = fclose(fp) == 0;
        if (!read_ok || !close_ok) { errno = EIO; return -1; }
        if (strcmp(state, "COMMITTED\n") == 0) {
            /* A durable COMMITTED marker wins: never restore pre-transaction data. */
            errno = EALREADY;
            return -1;
        }
        if (strcmp(state, "PREPARED\n") != 0) { errno = EINVAL; return -1; }
        if (restore_prepared() != 0) return -1;
    } else if (errno != ENOENT) {
        return -1;
    }
    remove_journal_files();
    return 0;
}

int bank_transaction_recover(void) {
    FILE *fp = fopen(JOURNAL_STATE, "r");
    if (!fp) {
        if (errno == ENOENT) {
            /* No prepared transaction: orphan backups are from pre-journal setup. */
            unlink(JOURNAL_STATE_TMP);
            unlink(CUSTOMERS_BACKUP);
            unlink(TRANSACTIONS_BACKUP);
            unlink(LOANS_BACKUP);
            (void)sync_data_dir();
            return 0;
        }
        return -1;
    }
    char state[32] = {0};
    int ok = fgets(state, sizeof(state), fp) != NULL;
    int close_ok = fclose(fp) == 0;
    if (!ok || !close_ok) { errno = EIO; return -1; }

    if (strcmp(state, "PREPARED\n") == 0) {
        if (restore_prepared() != 0) return -1;
        remove_journal_files();
        return 0;
    }
    if (strcmp(state, "COMMITTED\n") == 0) {
        remove_journal_files();
        return 0;
    }
    errno = EINVAL;
    return -1;
}
