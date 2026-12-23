#define _POSIX_C_SOURCE 200809L
#include "transaction.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int write_text(const char *path, const char *text) {
    FILE *fp = fopen(path, "w");
    if (!fp) return -1;
    int ok = fputs(text, fp) != EOF;
    if (fflush(fp) != 0) ok = 0;
    if (fclose(fp) != 0) ok = 0;
    return ok ? 0 : -1;
}

static int append_text(const char *path, const char *text) {
    FILE *fp = fopen(path, "a");
    if (!fp) return -1;
    int ok = fputs(text, fp) != EOF;
    if (fflush(fp) != 0) ok = 0;
    if (fclose(fp) != 0) ok = 0;
    return ok ? 0 : -1;
}

static int equals(const char *path, const char *expected) {
    char actual[1024];
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    size_t n = fread(actual, 1, sizeof(actual) - 1, fp);
    int read_error = ferror(fp);
    if (fclose(fp) != 0) return 0;
    actual[n] = '\0';
    return !read_error && strcmp(actual, expected) == 0;
}

static int setup(void) {
    return write_text("data/customers.csv", "customer-header\nA,100\n") ||
           write_text("data/transactions.csv", "transaction-header\n") ||
           write_text("data/loans.csv", "loan-header\nL,pending\n");
}

int main(void) {
    if (setup() != 0) { perror("test setup"); return 1; }

    /* PREPARED journal: recovery must restore every snapshot, including loans. */
    if (bank_transaction_begin() != 0) { perror("begin recovery test"); return 2; }
    if (append_text("data/customers.csv", "A,0\n") != 0 ||
        append_text("data/transactions.csv", "A,WITHDRAWAL,100\n") != 0 ||
        append_text("data/loans.csv", "L,approved\n") != 0) {
        perror("mutate recovery test files"); return 3;
    }
    if (bank_transaction_recover() != 0) { perror("recover prepared journal"); return 4; }
    if (!equals("data/customers.csv", "customer-header\nA,100\n") ||
        !equals("data/transactions.csv", "transaction-header\n") ||
        !equals("data/loans.csv", "loan-header\nL,pending\n")) {
        fprintf(stderr, "PREPARED recovery did not restore all three files\n"); return 5;
    }

    /* COMMIT: committed content must survive cleanup/recovery. */
    if (bank_transaction_begin() != 0) { perror("begin commit test"); return 6; }
    if (append_text("data/customers.csv", "B,200\n") != 0 ||
        append_text("data/transactions.csv", "B,DEPOSIT,100\n") != 0 ||
        append_text("data/loans.csv", "M,pending\n") != 0) {
        perror("mutate commit test files"); return 7;
    }
    if (bank_transaction_commit() != 0) { perror("commit test"); return 8; }
    if (bank_transaction_recover() != 0) { perror("recover committed journal"); return 9; }
    if (!equals("data/customers.csv", "customer-header\nA,100\nB,200\n") ||
        !equals("data/transactions.csv", "transaction-header\nB,DEPOSIT,100\n") ||
        !equals("data/loans.csv", "loan-header\nL,pending\nM,pending\n")) {
        fprintf(stderr, "COMMITTED recovery did not preserve committed files\n"); return 10;
    }

    puts("PASS: PREPARED recovery restores customers, transactions, and loans");
    puts("PASS: COMMITTED transaction preserves all three updated files");
    return 0;
}
