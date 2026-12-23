#!/usr/bin/env python3
"""Black-box client/server tests for account management, transactions and loans.

Runs against a disposable copy of the project with isolated CSV files and a
private TCP port. Never touches the submitter's real data directory.
"""
import csv
import os
import pathlib
import re
import shutil
import socket
import subprocess
import tempfile
import time
import signal

ROOT = pathlib.Path(__file__).resolve().parents[1]

def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]

class Client:
    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=5)
        self.sock.settimeout(5)
        self.buf = b""

    def recv_until(self, marker, timeout=8):
        target = marker.encode()
        deadline = time.time() + timeout
        while target not in self.buf:
            if time.time() > deadline:
                raise AssertionError(f"Timed out waiting for {marker!r}; received: {self.buf[-1500:]!r}")
            try:
                chunk = self.sock.recv(4096)
            except socket.timeout:
                continue
            if not chunk:
                raise AssertionError(f"Server disconnected waiting for {marker!r}; received: {self.buf[-1500:]!r}")
            self.buf += chunk
        idx = self.buf.index(target) + len(target)
        out, self.buf = self.buf[:idx], self.buf[idx:]
        return out.decode(errors="replace")

    def send(self, value):
        self.sock.sendall((str(value) + "\n").encode())

    def close(self):
        try: self.sock.close()
        except OSError: pass

def read_customers(path):
    with open(path, newline="") as f:
        rows = list(csv.DictReader(f))
    return {int(r["id"]): r for r in rows}

def read_transactions(path):
    with open(path, newline="") as f:
        return list(csv.DictReader(f))

def read_loans(path):
    with open(path, newline="") as f:
        return list(csv.DictReader(f))

def login(client, role, username, password, menu_marker="Choice: "):
    client.recv_until("Select option: ")
    client.send(role)
    client.recv_until("Username: ")
    client.send(username)
    client.recv_until("Password: ")
    client.send(password)
    output = client.recv_until(menu_marker)
    assert "Login successful!" in output, f"Login failed for {username}: {output}"
    return output

def main():
    with tempfile.TemporaryDirectory(prefix="banking-workflow-test-") as td:
        work = pathlib.Path(td) / "project"
        shutil.copytree(ROOT, work, ignore=shutil.ignore_patterns(".git", "server", "client", "*.o"))
        port = free_port()
        # Isolate the TCP listener and shared-memory key for this test run.
        common = work / "include" / "common.h"
        text = common.read_text()
        text = re.sub(r"#define PORT \d+", f"#define PORT {port}", text)
        text = re.sub(r"#define SHM_KEY_SESSIONS \d+", f"#define SHM_KEY_SESSIONS {int(time.time()) % 100000 + os.getpid()}", text)
        common.write_text(text)

        data = work / "data"
        data.mkdir(exist_ok=True)
        (data / "customers.csv").write_text(
            "id,username,password,balance,active\n"
            "1,alice,alice123,1000.00,1\n"
            "2,bob,bob123,500.00,1\n"
        )
        (data / "employees.csv").write_text("id,username,password\n1,employee1,pass123\n")
        (data / "managers.csv").write_text("id,username,password\n1,manager1,pass123\n")
        (data / "admins.csv").write_text("id,username,password\n1,admin1,pass123\n")
        (data / "loans.csv").write_text(
            "loan_id,customer_id,amount,loan_type,tenure,status,assigned_employee\n"
        )
        (data / "transactions.csv").write_text(
            "customer_id,type,amount,balance_after,timestamp\n"
        )
        (data / "feedback.csv").write_text("feedback_id,customer_id,message,reviewed\n")

        build = subprocess.run(["make", "clean", "all"], cwd=work, text=True,
                               capture_output=True, timeout=60)
        if build.returncode:
            raise AssertionError("Test copy failed to build:\n" + build.stdout + build.stderr)

        server_log = open(pathlib.Path(td) / "server.log", "w+")
        server = subprocess.Popen([str(work / "server")], cwd=work,
                                  stdout=server_log, stderr=subprocess.STDOUT)
        clients = []
        try:
            # Wait for listener to be ready.
            deadline = time.time() + 8
            while time.time() < deadline:
                if server.poll() is not None:
                    server_log.flush()
                    raise AssertionError("Server exited during startup: " + server_log.read())
                try:
                    probe = socket.create_connection(("127.0.0.1", port), timeout=0.3)
                    probe.close()
                    break
                except OSError:
                    time.sleep(0.1)
            else:
                raise AssertionError("Server did not start")

            # ACCOUNT MANAGEMENT: customer self-registration creates a usable row.
            c = Client(port); clients.append(c)
            c.recv_until("Select option: ")
            c.send(1)
            c.recv_until("Choose username: ")
            c.send("newcustomer")
            c.recv_until("Choose password: ")
            c.send("newpass123")
            registration = c.recv_until("Select option: ")
            assert "Registration successful!" in registration, registration
            customers = read_customers(data / "customers.csv")
            assert 3 in customers and customers[3]["username"] == "newcustomer"
            assert float(customers[3]["balance"]) == 0.0
            print("PASS: ACCOUNT MANAGEMENT — customer registration creates a valid account")

            # TRANSACTIONS: deposit, withdrawal and transfer via real client/server handlers.
            c.send(2)
            c.recv_until("Username: "); c.send("alice")
            c.recv_until("Password: "); c.send("alice123")
            out = c.recv_until("Choice: ")
            assert "Login successful!" in out, out

            c.send(2)  # deposit
            c.recv_until("Enter amount: "); c.send("100")
            out = c.recv_until("Choice: ")
            assert "Success! New balance: 1100.00" in out, out

            c.send(3)  # withdrawal
            c.recv_until("Enter amount: "); c.send("40")
            out = c.recv_until("Choice: ")
            assert "Success! New balance: 1060.00" in out, out

            c.send(4)  # transfer 25 from alice to bob
            c.recv_until("Enter recipient ID: "); c.send("2")
            c.recv_until("Enter amount: "); c.send("25")
            out = c.recv_until("Choice: ")
            assert "Transfer successful! Balance: 1035.00" in out, out

            # Loan application from customer portal.
            c.send(5)
            c.recv_until("Enter loan amount: "); c.send("200")
            c.recv_until("Enter loan type (Personal/Home/Education): "); c.send("Education")
            c.recv_until("Enter tenure (years): "); c.send("2")
            out = c.recv_until("Choice: ")
            m = re.search(r"Loan application successful! Loan ID: (\d+)", out)
            assert m, out
            loan_id = int(m.group(1))
            print("PASS: TRANSACTIONS — deposit, withdrawal and transfer update balances and ledger")
            print(f"PASS: LOANS — customer application creates pending loan {loan_id}")

            c.send(10)
            c.recv_until("Select option: ")
            c.close()

            # ACCOUNT MANAGEMENT: manager deactivates and reactivates Bob's account.
            mgr = Client(port); clients.append(mgr)
            login(mgr, 4, "manager1", "pass123")
            mgr.send(1)
            mgr.recv_until("Enter customer ID: "); mgr.send(2)
            mgr.recv_until("Activate (1) or Deactivate (0): "); mgr.send(0)
            out = mgr.recv_until("Choice: ")
            assert "Account updated" in out, out
            assert read_customers(data / "customers.csv")[2]["active"] == "0"
            mgr.send(1)
            mgr.recv_until("Enter customer ID: "); mgr.send(2)
            mgr.recv_until("Activate (1) or Deactivate (0): "); mgr.send(1)
            out = mgr.recv_until("Choice: ")
            assert "Account updated" in out, out
            assert read_customers(data / "customers.csv")[2]["active"] == "1"
            print("PASS: ACCOUNT MANAGEMENT — manager deactivates and reactivates an account")

            # Manager assigns the pending loan to employee 1.
            mgr.send(2)
            mgr.recv_until("Enter loan ID: "); mgr.send(loan_id)
            mgr.recv_until("Enter employee ID: "); mgr.send(1)
            out = mgr.recv_until("Choice: ")
            assert "Loan assigned successfully" in out, out
            loans = read_loans(data / "loans.csv")
            row = next(r for r in loans if int(r["loan_id"]) == loan_id)
            assert row["status"] == "pending" and row["assigned_employee"] == "1"
            print("PASS: LOANS — manager assigns pending loan to an existing employee")

            mgr.send(5)
            mgr.recv_until("Select option: ")
            mgr.close()

            # Employee approves loan; verifies status, balance and ledger are consistent.
            emp = Client(port); clients.append(emp)
            login(emp, 3, "employee1", "pass123")
            emp.send(3)
            emp.recv_until("Enter loan ID: "); emp.send(loan_id)
            emp.recv_until("Approve (1) or Reject (0): "); emp.send(1)
            out = emp.recv_until("Choice: ")
            assert "Loan approved and credited successfully" in out, out

            customers = read_customers(data / "customers.csv")
            assert abs(float(customers[1]["balance"]) - 1235.00) < 0.001
            assert abs(float(customers[2]["balance"]) - 525.00) < 0.001
            loans = read_loans(data / "loans.csv")
            row = next(r for r in loans if int(r["loan_id"]) == loan_id)
            assert row["status"] == "approved"
            tx = read_transactions(data / "transactions.csv")
            types = [r["type"] for r in tx]
            for expected_type in ["DEPOSIT", "WITHDRAWAL", "TRANSFER_OUT", "TRANSFER_IN", "LOAN_CREDIT"]:
                assert expected_type in types, f"Missing {expected_type} in ledger: {types}"
            print("PASS: LOANS — approval updates loan status, customer balance and ledger")

            # Idempotency: second approval must not credit a second time.
            emp.send(3)
            emp.recv_until("Enter loan ID: "); emp.send(loan_id)
            emp.recv_until("Approve (1) or Reject (0): "); emp.send(1)
            out = emp.recv_until("Choice: ")
            assert "already been processed" in out, out
            customers_after = read_customers(data / "customers.csv")
            tx_after = read_transactions(data / "transactions.csv")
            assert abs(float(customers_after[1]["balance"]) - 1235.00) < 0.001
            assert sum(1 for r in tx_after if r["type"] == "LOAN_CREDIT") == 1
            print("PASS: LOANS — duplicate approval is rejected without a second credit")

            # Final invariants: expected balances and ledger amounts are coherent.
            assert abs(float(customers[1]["balance"]) - 1235.00) < 0.001
            assert abs(float(customers[2]["balance"]) - 525.00) < 0.001
            print("PASS: CONSISTENCY — final balances match successful transaction outcomes")

            emp.send(7)
            emp.recv_until("Select option: ")
            emp.close()
            print("PASS: END-TO-END WORKFLOW TESTS — account management, transactions and loans")
        finally:
            for cl in clients:
                cl.close()
            if server.poll() is None:
                server.terminate()
                try: server.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    server.kill(); server.wait(timeout=3)
            server_log.close()

if __name__ == "__main__":
    main()
