#ifndef TRANSACTION_H
#define TRANSACTION_H

/*
 * Snapshot-based recovery journal for CSV financial operations.
 * Call while holding lock_bank_transactions().
 */
int bank_transaction_begin(void);
int bank_transaction_commit(void);
int bank_transaction_rollback(void);

/* Run once at server startup, before accepting clients. */
int bank_transaction_recover(void);

#endif
