
CC = gcc
CFLAGS = -g -std=gnu11 -Wall -Iinclude
LDFLAGS = -pthread

SERVER_SRC = src/server.c src/auth.c src/customer.c src/employee.c src/manager.c src/admin.c src/utils.c src/session_manager.c src/transaction.c
CLIENT_SRC = src/client.c

SERVER = server
CLIENT = client

all: $(SERVER) $(CLIENT)
	@echo "Build complete!"

$(SERVER): $(SERVER_SRC)
	$(CC) $(CFLAGS) $(SERVER_SRC) -o $(SERVER) $(LDFLAGS)

$(CLIENT): $(CLIENT_SRC)
	$(CC) $(CFLAGS) $(CLIENT_SRC) -o $(CLIENT)

run-server: $(SERVER)
	./$(SERVER)

run-client: $(CLIENT)
	./$(CLIENT)

clean:
	rm -f *.o $(SERVER) $(CLIENT)

test:
	bash tests/run_transaction_recovery.sh
	bash tests/run_atomicity_crash.sh
	bash tests/run_concurrency_acid.sh
	bash tests/run_durability.sh
	bash tests/run_workflow_integration.sh
	python3 tests/test_admin_workflows.py

setup:
	@mkdir -p data
	@echo "id,username,password,balance,active" > data/customers.csv
	@echo "1,customer1,pass123,1000.0,1" >> data/customers.csv
	@echo "2,customer2,pass123,2000.0,1" >> data/customers.csv
	@echo "3,alice,alice123,5000.0,1" >> data/customers.csv
	@echo "4,bob,bob123,3000.0,1" >> data/customers.csv
	@echo "id,username,password" > data/employees.csv
	@echo "1,employee1,pass123" >> data/employees.csv
	@echo "id,username,password" > data/managers.csv
	@echo "1,manager1,pass123" >> data/managers.csv
	@echo "id,username,password" > data/admins.csv
	@echo "1,admin1,pass123" >> data/admins.csv
	@echo "customer_id,type,amount,balance_after,timestamp" > data/transactions.csv
	@echo "loan_id,customer_id,amount,loan_type,tenure,status,assigned_employee" > data/loans.csv
	@echo "feedback_id,customer_id,message,reviewed" > data/feedback.csv
	@echo "Data setup complete"

rebuild: clean all

.PHONY: all clean run-server run-client setup rebuild test
