# Banking System Test Plan

Use only disposable test data. Back up the `data/` directory before every test.

## Build
```bash
make clean && make
```

## Functional tests
- Deposit a positive amount and verify the balance and ledger.
- Withdraw less than the balance and verify the balance and ledger.
- Attempt zero, negative, non-numeric, and extremely large amounts; verify rejection.
- Attempt a withdrawal greater than the available balance; verify rejection and no balance change.
- Transfer to an existing, active, different account; verify both balances and both ledger entries.
- Transfer to an invalid ID, inactive account, or the same account; verify rejection and no balance change.
- Approve a pending loan once; retry the same loan and verify the second attempt is rejected.

## Concurrency tests
- Open two clients logged into the same test account.
- Attempt withdrawals whose combined amount exceeds the initial balance.
- Expected: at most the amount supported by the initial balance succeeds; the account never becomes negative.
- Run transfers concurrently and verify the sum of balances is unchanged (excluding any explicitly configured fees).

## Consistency checks
After each test, compare `data/customers.csv`, `data/loans.csv`, and `data/transactions.csv`. Any operation that reports success must have matching records.

## Current status and limitations
The project now has a snapshot-based recovery journal for `customers.csv`, `transactions.csv`, and `loans.csv`, integrated into deposit/withdrawal, transfer, loan decision, loan application, and loan assignment paths. The automated helper test covers PREPARED recovery and committed-state cleanup for all three files. This is not a complete end-to-end crash-safety proof; perform the failure-injection and concurrent-client tests below before making strong ACID claims.


## Synchronization checks for this update

1. Build with `make clean && make`; expect no warnings or errors.
2. Run at least two clients concurrently and repeatedly deposit/withdraw/transfer on the same accounts.
3. While those operations run, process a loan and change account activation or customer records from another role.
4. Verify no lost updates, duplicate IDs, malformed CSV rows, or success messages after failed writes.
5. Verify the `data/banking.lock` file exists after the first mutating operation and is never replaced by CSV rename operations.
6. Repeat the tests with separate server processes if the deployment allows more than one server process to access the same data directory.

The journal helper has an automated recovery test, but the broader client/server and crash-injection scenarios below remain manual. These tests are not yet an automated proof of full ACID compliance.


## Step 2 — journal and recovery tests

1. Run `tests/run_transaction_recovery.sh`. Expected: PREPARED recovery restores customers, transactions, and loans; committed updates remain after cleanup.
2. Deposit and withdrawal: verify `customers.csv` and `transactions.csv` update together.
3. Transfer: verify both balances and both ledger rows update; total balance must be unchanged.
4. Loan approval: verify `loans.csv` status, `customers.csv` balance, and `transactions.csv` ledger are all updated exactly once.
5. Retry an approved loan ID. Expected: rejected with no additional credit or ledger entry.
6. Ordinary failure: simulate a failed write/rename in a disposable test copy; operation must report failure and restore original records.
7. Prepared-journal recovery: create a PREPARED journal, modify all three CSVs, restart/recover, and verify all three snapshots are restored before clients are accepted.
8. Committed-journal recovery: leave a valid COMMITTED state and backups, restart/recover, and verify committed data remains and journal files are cleaned.
9. Repeat recovery after interruption during restore; backups should remain until all restores finish.

Run manual/failure-injection scenarios only against a disposable copy of `data/`, never against real data. The automated helper test is not a substitute for end-to-end server crash tests.


## Automated regression suite

From the project root run `make test`. The concurrency suite launches eight child processes, each executing 25 serialized deposit-like operations using `lock_bank_transactions()` and the snapshot journal, and verifies the final balance and ledger row count. It then simulates a child process terminating after a `PREPARED` journal and partial file mutation, and checks that recovery restores the original balance and ledger. These tests exercise the shared lock/journal components, not every menu-driven server path or every possible crash point.

## Consistency, isolation, and durability evidence

Run all automated checks from the repository root:

```bash
make clean && make
make test
```

The suites report distinct evidence:

- **Consistency:** concurrent deposit-like operations must leave the balance equal to the initial balance plus the sum of ledger amounts, with the expected number of valid ledger rows.
- **Isolation:** eight independent worker processes perform 200 journaled operations under the shared lock; no updates may be lost.
- **Durability (process-exit scope):** a child process commits a balance and ledger update, exits, and a fresh recovery call verifies the committed values remain present.
- **Crash recovery:** a child exits after the PREPARED journal is written and a partial mutation is made; recovery must restore the pre-transaction files.

These are component-level tests of the shared lock and transaction journal. They do not alone prove every live client/server handler is race-free, nor do they simulate physical power loss, faulty storage, or every possible failure point. Those need separate integration/fault-injection tests before claiming exhaustive ACID compliance.


## End-to-end feature tests (automated)

Run:
```bash
bash tests/run_workflow_integration.sh
```

This test creates a temporary copy of the project with disposable CSV files and a private TCP port. It starts the real server and drives its socket protocol, so it tests menu handlers rather than only calling the journal helper.

Expected passing checks:
1. **Account management:** customer self-registration creates a new active account; manager can deactivate and reactivate an account.
2. **Transactions:** customer deposits 100, withdraws 40, and transfers 25 to another customer. The expected balances before loan credit are Alice 1035.00 and Bob 525.00; both transfer ledger entries must exist.
3. **Loan application and assignment:** customer applies for a 200.00 education loan; manager assigns it to employee 1.
4. **Loan approval:** employee approves the pending loan; loan status becomes `approved`, Alice's balance becomes 1235.00, and exactly one `LOAN_CREDIT` entry is recorded.
5. **Duplicate approval:** reprocessing the same loan must be rejected and must not change the balance or add another loan-credit row.
6. **Final consistency:** all expected account balances and transaction types must match the successful workflow.

The integration test modifies only a temporary copy and never changes the submission's own `data/*.csv` files. It validates these specific paths; it is not proof of every possible error or crash scenario.


## Automated atomicity crash-injection test

Run `bash tests/run_atomicity_crash.sh` or use `make test`. In a temporary directory, the test starts a child process, records a PREPARED journal, modifies `customers.csv`, `transactions.csv`, and `loans.csv`, then exits without COMMIT or rollback. The parent simulates startup recovery and checks that all three files exactly match their pre-transaction contents. It runs recovery a second time to check that cleanup is repeatable. Expected: both atomicity checks pass.

## Automated durability test

Run `bash tests/run_durability.sh` or use `make test`. The test commits a balance update, ledger entry, and loan-status update in a child process, waits for the child to exit, then performs recovery and verifies all committed values remain. This tests process-exit persistence and recovery only; it does not simulate sudden power loss, kernel crash, storage-controller failure, or physical disk failure.


## Administrator module integration tests (automated)

Run `python3 tests/test_admin_workflows.py` or `make test`. The test uses a temporary project copy, isolated CSV fixtures, and a private TCP port. It checks: (1) add employee and persist the generated ID/credentials; (2) modify employee username/password; (3) modify customer username/password while preserving balance and active status; (4) promote an employee to manager and verify removal from employees; (5) demote a manager to employee and verify role migration; (6) reject an incorrect current admin password without changing it; (7) accept a correct current password and persist the new password; (8) authenticate with the new password and reject the old one. It does not modify the submission data files.
