#!/usr/bin/env python3
"""Black-box administrator module regression tests on an isolated server/data copy."""
import csv, os, pathlib, re, shutil, socket, subprocess, tempfile, time
ROOT = pathlib.Path(__file__).resolve().parents[1]

def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0)); return s.getsockname()[1]

class Client:
    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=5)
        self.sock.settimeout(5); self.buf = b""
    def recv_until(self, marker, timeout=8):
        target=marker.encode(); deadline=time.time()+timeout
        while target not in self.buf:
            if time.time()>deadline: raise AssertionError(f"Timeout waiting for {marker!r}; got {self.buf[-1200:]!r}")
            try: chunk=self.sock.recv(4096)
            except socket.timeout: continue
            if not chunk: raise AssertionError(f"Disconnected waiting for {marker!r}; got {self.buf[-1200:]!r}")
            self.buf += chunk
        idx=self.buf.index(target)+len(target); out,self.buf=self.buf[:idx],self.buf[idx:]
        return out.decode(errors="replace")
    def send(self, v): self.sock.sendall((str(v)+"\n").encode())
    def close(self): self.sock.close()

def rows(path):
    with open(path, newline="") as f: return list(csv.DictReader(f))
def login(c, role, user, password):
    c.recv_until("Select option: "); c.send(role)
    c.recv_until("Username: "); c.send(user)
    c.recv_until("Password: "); c.send(password)
    out=c.recv_until("Choice: ")
    assert "Login successful!" in out, out

def main():
  with tempfile.TemporaryDirectory(prefix="banking-admin-test-") as td:
    work=pathlib.Path(td)/"project"
    shutil.copytree(ROOT,work,ignore=shutil.ignore_patterns(".git","server","client","*.o"))
    port=free_port(); common=work/"include/common.h"; t=common.read_text()
    t=re.sub(r"#define PORT \d+",f"#define PORT {port}",t)
    t=re.sub(r"#define SHM_KEY_SESSIONS \d+",f"#define SHM_KEY_SESSIONS {int(time.time())%100000+os.getpid()}",t); common.write_text(t)
    d=work/"data"; d.mkdir(exist_ok=True)
    (d/"customers.csv").write_text("id,username,password,balance,active\n1,alice,alice123,1000.00,1\n2,bob,bob123,500.00,1\n")
    (d/"employees.csv").write_text("id,username,password\n1,employee1,pass123\n")
    (d/"managers.csv").write_text("id,username,password\n1,manager1,pass123\n")
    (d/"admins.csv").write_text("id,username,password\n1,admin1,pass123\n")
    (d/"loans.csv").write_text("loan_id,customer_id,amount,loan_type,tenure,status,assigned_employee\n")
    (d/"transactions.csv").write_text("customer_id,type,amount,balance_after,timestamp\n")
    (d/"feedback.csv").write_text("feedback_id,customer_id,message,reviewed\n")
    b=subprocess.run(["make","clean","all"],cwd=work,text=True,capture_output=True,timeout=60)
    assert b.returncode==0,b.stdout+b.stderr
    log=open(pathlib.Path(td)/"server.log","w+")
    server=subprocess.Popen([str(work/"server")],cwd=work,stdout=log,stderr=subprocess.STDOUT)
    clients=[]
    try:
      end=time.time()+8
      while time.time()<end:
        if server.poll() is not None: log.flush(); raise AssertionError("Server stopped: "+log.read())
        try: p=socket.create_connection(("127.0.0.1",port),timeout=.2); p.close(); break
        except OSError: time.sleep(.1)
      else: raise AssertionError("Server failed to start")
      c=Client(port); clients.append(c); login(c,5,"admin1","pass123")
      # Add employee
      c.send(1); c.recv_until("Enter username: "); c.send("newemployee"); c.recv_until("Enter password: "); c.send("empnew123")
      out=c.recv_until("Choice: "); assert "Employee created! ID: 2" in out,out
      emps=rows(d/"employees.csv"); assert any(r["id"]=="2" and r["username"]=="newemployee" and r["password"]=="empnew123" for r in emps),emps
      print("PASS: administrator creates employee and persists credentials")
      # Modify employee credentials
      c.send(3); c.recv_until("Enter employee ID: "); c.send(2); c.recv_until("New username (- to skip): "); c.send("renamedemployee"); c.recv_until("New password (- to skip): "); c.send("empupdated123")
      out=c.recv_until("Choice: "); assert "Employee updated" in out,out
      emps=rows(d/"employees.csv"); assert any(r["id"]=="2" and r["username"]=="renamedemployee" and r["password"]=="empupdated123" for r in emps),emps
      print("PASS: administrator modifies employee credentials")
      # Modify customer username/password while preserving balance/active
      c.send(2); c.recv_until("Enter customer ID: "); c.send(1); c.recv_until("New username (- to skip): "); c.send("alice_updated"); c.recv_until("New password (- to skip): "); c.send("alice_updated_pw")
      out=c.recv_until("Choice: "); assert "Customer updated" in out,out
      cust=rows(d/"customers.csv"); a=next(r for r in cust if r["id"]=="1")
      assert a["username"]=="alice_updated" and a["password"]=="alice_updated_pw" and float(a["balance"])==1000 and a["active"]=="1",a
      print("PASS: administrator modifies customer details without changing balance/status")
      # Promote employee ID 1, verify moved from employees to managers.
      c.send(4); c.recv_until("Choice: "); c.send(1); c.recv_until("Enter employee ID to promote: "); c.send(1)
      out=c.recv_until("Choice: "); assert "promoted to Manager" in out,out
      assert not any(r["id"]=="1" for r in rows(d/"employees.csv")),rows(d/"employees.csv")
      assert any(r["username"]=="employee1" and r["password"]=="pass123" for r in rows(d/"managers.csv")),rows(d/"managers.csv")
      print("PASS: administrator promotes employee to manager")
      # Demote manager ID 2 (new manager ID is 2) and verify role migration.
      c.send(4); c.recv_until("Choice: "); c.send(2); c.recv_until("Enter manager ID to demote: "); c.send(2)
      out=c.recv_until("Choice: "); assert "demoted to Employee" in out,out
      assert not any(r["id"]=="2" for r in rows(d/"managers.csv")),rows(d/"managers.csv")
      assert any(r["username"]=="employee1" and r["password"]=="pass123" for r in rows(d/"employees.csv")),rows(d/"employees.csv")
      print("PASS: administrator demotes manager to employee")
      # Wrong current password rejected, correct password changes admin credential.
      c.send(5); c.recv_until("Enter current password: "); c.send("wrongpass"); c.recv_until("Enter new password: "); c.send("shouldnotapply")
      out=c.recv_until("Choice: "); assert "Incorrect password" in out,out
      assert rows(d/"admins.csv")[0]["password"]=="pass123"
      c.send(5); c.recv_until("Enter current password: "); c.send("pass123"); c.recv_until("Enter new password: "); c.send("adminnew123")
      out=c.recv_until("Choice: "); assert "Password changed successfully" in out,out
      assert rows(d/"admins.csv")[0]["password"]=="adminnew123"
      print("PASS: administrator password change rejects wrong current password and accepts correct one")
      # Logout and prove new password works, old password does not.
      c.send(6); c.recv_until("Select option: "); c.send(5); c.recv_until("Username: "); c.send("admin1"); c.recv_until("Password: "); c.send("adminnew123")
      out=c.recv_until("Choice: "); assert "Login successful!" in out,out
      print("PASS: changed administrator password authenticates successfully")
      c.send(6); c.recv_until("Select option: "); c.send(5); c.recv_until("Username: "); c.send("admin1"); c.recv_until("Password: "); c.send("pass123")
      out=c.recv_until("Select option: "); assert "Authentication failed!" in out,out
      print("PASS: old administrator password is rejected after password change")
      print("ALL ADMINISTRATOR WORKFLOW TESTS PASSED")
    finally:
      for c in clients: c.close()
      server.terminate()
      try: server.wait(timeout=3)
      except subprocess.TimeoutExpired: server.kill(); server.wait()
      log.close()
if __name__=="__main__": main()
