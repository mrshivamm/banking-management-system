# Automated Test Results

## Commands

Run from the project root on Linux:

```bash
make clean && make
make test
```

## Results from the packaged project

- **Build — PASS:** server and client compile with `-Wall`, no compiler warnings/errors.
- **Journal recovery — PASS:** prepared recovery restores `customers.csv`, `transactions.csv`, and `loans.csv`; committed data is preserved.
- **Isolation — PASS for tested scenario:** 8 worker processes complete 200 serialized journaled deposit-like operations without lost updates.
- **Consistency — PASS for tested scenarios:** final balances, expected ledger row counts, and ledger amount totals agree.
- **Atomicity crash injection — PASS for tested scenario:** a child modifies customer balance, transaction ledger, and loan status, then exits before COMMIT. Recovery restores all three original files; a second recovery leaves them unchanged.
- **Crash recovery — PASS for tested scenario:** the concurrency suite also exits a child after a PREPARED journal and partial mutation; recovery restores the original balance and ledger.
- **Durability — PASS for process-exit scenario:** a committed balance, ledger entry, and loan status remain after the worker process exits and recovery runs. This is not a physical power-loss test.
- **Account management integration — PASS:** a customer registers successfully; a manager deactivates and reactivates an account.
- **Transaction integration — PASS:** the actual TCP server handles deposit, withdrawal, and transfer; balances and ledger records are verified.
- **Loan integration — PASS:** the actual TCP server handles loan application, manager assignment, employee approval, loan-credit ledger creation, and duplicate-approval rejection.
- **Final consistency integration — PASS:** Alice ends at 1235.00 and Bob at 525.00 in the disposable scenario; the loan is approved and the ledger contains one `LOAN_CREDIT`.

The end-to-end workflow test runs in a temporary copy with isolated CSV fixtures and a private TCP port. It does not alter the project's included data.

## Evidence scope and limitations

These tests demonstrate the specific paths and failure scenarios listed above. They do **not** prove exhaustive ACID compliance across every possible code path, interleaving, crash point, physical power loss, or storage failure. In particular, the stress test exercises the shared lock/journal protocol with test operations; the end-to-end test exercises selected live server handlers. Full production-grade guarantees would require broader fault injection and testing of every financial write path.

- **Administrator module integration — PASS:** employee creation and modification; customer detail modification with balance/status preservation; employee promotion and manager demotion; current-password validation; new-password login success and old-password login rejection. Executed against the actual TCP server in an isolated temporary copy.
