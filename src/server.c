#include "common.h"
#include "auth.h"
#include "customer.h"
#include "employee.h"
#include "manager.h"
#include "admin.h"
#include "utils.h"
#include "session_manager.h"
#include "transaction.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/stat.h>


void* handle_client(void *arg) {
    int sock = *(int*)arg;
    free(arg);

    char buffer[BUFFER_SIZE];

    while (1) {
        send_message(sock,
            "\n=== Banking Management System ===\n"
            "1. Register as Customer\n"
            "2. Login as Customer\n"
            "3. Login as Employee\n"
            "4. Login as Manager\n"
            "5. Login as Admin\n"
            "6. Exit\n"
            "Select option: ");

        if (!read_input(sock, buffer, BUFFER_SIZE))
            break;

        int choice = atoi(buffer);

        if (choice == 6) {
            send_message(sock, "Goodbye!\n");
            break;
        }

        /* Customer registration */
        if (choice == 1) {
            char username[50];
            char password[50];
            int new_user_id;

            send_message(sock, "\n=== Customer Registration ===\n");

            send_message(sock, "Choose username: ");

            if (!read_input(sock, buffer, BUFFER_SIZE))
                break;

            if (strlen(buffer) == 0 || strlen(buffer) >= sizeof(username)) {
                send_message(sock, "Invalid username length.\n");
                continue;
            }
            snprintf(username, sizeof(username), "%.*s",(int)sizeof(username) - 1, buffer);


            send_message(sock, "Choose password: ");

            if (!read_input(sock, buffer, BUFFER_SIZE))
                break;

            if (strlen(buffer) == 0 || strlen(buffer) >= sizeof(password)) {
                send_message(sock, "Invalid password length.\n");
                continue;
            }
           snprintf(password, sizeof(password), "%.*s",(int)sizeof(password) - 1, buffer);

            int result = register_customer( username, password, &new_user_id);

            if (result == 1) {
                char message[128];
                snprintf(message, sizeof(message),
                    "\nRegistration successful!\n"
                    "Your Customer ID: %d\n"
                    "You can now log in.\n",
                    new_user_id);
                send_message(sock, message);
            } else if (result == 0) {
                send_message(sock,
                    "Username already exists. Please choose another.\n");
            } else {
                send_message(sock,
                    "Registration failed. Please check your input and try again.\n");
            }

            continue;
        }

        int role;

        switch (choice) {
            case 2: role = ROLE_CUSTOMER; break;
            case 3: role = ROLE_EMPLOYEE; break;
            case 4: role = ROLE_MANAGER; break;
            case 5: role = ROLE_ADMIN; break;
            default:
                send_message(sock, "Invalid choice!\n");
                continue;
        }

        send_message(sock, "Username: ");

        if (!read_input(sock, buffer, BUFFER_SIZE))
            break;

        char username[50];

        if (strlen(buffer) >= sizeof(username)) {
            send_message(sock, "Username too long.\n");
            continue;
        }
        snprintf(username, sizeof(username), "%.*s",(int)sizeof(username) - 1, buffer);

        send_message(sock, "Password: ");

        if (!read_input(sock, buffer, BUFFER_SIZE))
            break;

        char password[50];

        if (strlen(buffer) >= sizeof(password)) {
            send_message(sock, "Password too long.\n");
            continue;
        }
        snprintf(password, sizeof(password), "%.*s",(int)sizeof(password) - 1, buffer);

        int user_id;

        if (authenticate(role, username, password, &user_id)) {
            send_message(sock, "\nLogin successful!\n");

            switch (role) {
                case ROLE_CUSTOMER:
                    handle_customer(sock, user_id);
                    break;
                case ROLE_EMPLOYEE:
                    handle_employee(sock, user_id);
                    break;
                case ROLE_MANAGER:
                    handle_manager(sock, user_id);
                    break;
                case ROLE_ADMIN:
                    handle_admin(sock, user_id);
                    break;
            }

            logout_user(role, user_id);
            send_message(sock, "\nLogged out.\n");
        } else {
            send_message(sock, "\nAuthentication failed!\n");
        }
    }

    close(sock);
    return NULL;
}


int main() {
    mkdir(DATA_DIR, 0755);

    /* Recover an interrupted financial operation before accepting clients. */
    int recovery_lock = lock_bank_transactions();
    if (recovery_lock < 0) {
        fprintf(stderr, "Cannot acquire bank lock for startup recovery\\n");
        return EXIT_FAILURE;
    }
    if (bank_transaction_recover() != 0) {
        perror("Financial transaction recovery failed");
        unlock_bank_transactions(recovery_lock);
        fprintf(stderr, "Refusing to start with an unresolved transaction journal.\\n");
        return EXIT_FAILURE;
    }
    if (unlock_bank_transactions(recovery_lock) != 0) {
        fprintf(stderr, "Cannot release bank lock after startup recovery\\n");
        return EXIT_FAILURE;
    }

    init_session_manager();

    int server_sock = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    setsockopt(server_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(PORT);

    bind(server_sock, (struct sockaddr*)&addr, sizeof(addr));
    listen(server_sock, 10);

    printf("Server listening on port %d\n", PORT);

    while (1) {
        int client_sock = accept(server_sock, NULL, NULL);
        int *sock_ptr = malloc(sizeof(int));
        *sock_ptr = client_sock;

        pthread_t tid;
        pthread_create(&tid, NULL, handle_client, sock_ptr);
        pthread_detach(tid);
    }

    return 0;
}
