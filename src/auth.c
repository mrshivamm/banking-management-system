#include "auth.h"
#include "common.h"
#include "utils.h"
#include "session_manager.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/file.h>
#include <unistd.h>

static const char* get_csv_path(int role) {
    static char path[100];
    const char *files[] = {"", "customers.csv", "employees.csv", "managers.csv", "admins.csv"};
    snprintf(path, 100, "%s/%s", DATA_DIR, files[role]);
    return path;
}

int authenticate(int role, const char *username, const char *password, int *user_id) {
    FILE *fp = fopen(get_csv_path(role), "r");

    printf("DEBUG: Trying to open: %s\n", get_csv_path(role));

    if (!fp) {
        printf("DEBUG: Cannot open file!\n");
        return 0;
    }

    printf("DEBUG: File opened successfully\n");
    printf("DEBUG: Looking for user='%s' pass='%s'\n", username, password);

    char line[256];
    fgets(line, sizeof(line), fp); // Skip header

    while (fgets(line, sizeof(line), fp)) {
        int id;
        char user[50], pass[50];

        if (role == ROLE_CUSTOMER) {
            double balance;
            int active;
            if (sscanf(line, "%d,%49[^,],%49[^,],%lf,%d", &id, user, pass, &balance, &active) == 5) {
                printf("DEBUG: Read line - id=%d user='%s' pass='%s' active=%d\n", id, user, pass, active);

                if (strcmp(user, username) == 0 && strcmp(pass, password) == 0 && active) {
                    printf("DEBUG: Match found! Checking session...\n");
                    if (check_and_register_login(role, id)) {
                        *user_id = id;
                        fclose(fp);
                        printf("DEBUG: Login successful\n");
                        return 1;
                    } else {
                        printf("DEBUG: Already logged in\n");
                    }
                }
            }
        } else {
            if (sscanf(line, "%d,%49[^,],%49[^\n]", &id, user, pass) == 3) {
                if (strcmp(user, username) == 0 && strcmp(pass, password) == 0) {
                    if (check_and_register_login(role, id)) {
                        *user_id = id;
                        fclose(fp);
                        return 1;
                    }
                }
            }
        }
    }

    printf("DEBUG: No match found\n");
    fclose(fp);
    return 0;
}


// int authenticate(int role, const char *username, const char *password, int *user_id) {
//     FILE *fp = fopen(get_csv_path(role), "r");
//     if (!fp) return 0;
//
//     char line[256];
//     fgets(line, sizeof(line), fp);
//
//     while (fgets(line, sizeof(line), fp)) {
//         int id;
//         char user[50], pass[50];
//
//         if (role == ROLE_CUSTOMER) {
//             double balance;
//             int active;
//             if (sscanf(line, "%d,%49[^,],%49[^,],%lf,%d", &id, user, pass, &balance, &active) == 5) {
//                 if (strcmp(user, username) == 0 && strcmp(pass, password) == 0 && active) {
//                     if (check_and_register_login(role, id)) {
//                         *user_id = id;
//                         fclose(fp);
//                         return 1;
//                     }
//                 }
//             }
//         } else {
//             if (sscanf(line, "%d,%49[^,],%49[^\n]", &id, user, pass) == 3) {
//                 if (strcmp(user, username) == 0 && strcmp(pass, password) == 0) {
//                     if (check_and_register_login(role, id)) {
//                         *user_id = id;
//                         fclose(fp);
//                         return 1;
//                     }
//                 }
//             }
//         }
//     }
//
//     fclose(fp);
//     return 0;
// }

void logout_user(int role, int user_id) {
    register_logout(role, user_id);
}

static int register_customer_locked_impl(const char *username,
                                         const char *password,
                                         int *new_user_id) {
    if (!username || !password || !new_user_id ||
        username[0] == '\0' || password[0] == '\0' ||
        strlen(username) >= 50 || strlen(password) >= 50 ||
        strchr(username, ',') || strchr(password, ',') ||
        strchr(username, '\n') || strchr(password, '\n') ||
        strchr(username, '\r') || strchr(password, '\r')) {
        return -1;
    }

    char path[128];
    snprintf(path, sizeof(path), "%s/customers.csv", DATA_DIR);

    FILE *fp = fopen(path, "r+");
    if (!fp) {
        perror("Opening customers.csv");
        return -1;
    }

    int fd = fileno(fp);
    if (flock(fd, LOCK_EX) == -1) {
        fclose(fp);
        return -1;
    }

    char line[256];
    int max_id = 0;

    if (!fgets(line, sizeof(line), fp)) {
        flock(fd, LOCK_UN);
        fclose(fp);
        return -1;
    }

    while (fgets(line, sizeof(line), fp)) {
        int id, active;
        double balance;
        char user[50], pass[50];

        if (sscanf(line, "%d,%49[^,],%49[^,],%lf,%d",
                   &id, user, pass, &balance, &active) == 5) {
            if (id > max_id)
                max_id = id;

            if (strcmp(user, username) == 0) {
                flock(fd, LOCK_UN);
                fclose(fp);
                return 0;
            }
        }
    }

    if (fseek(fp, 0, SEEK_END) != 0) {
        flock(fd, LOCK_UN);
        fclose(fp);
        return -1;
    }

    int id = max_id + 1;

    if (fprintf(fp, "%d,%s,%s,0.00,1\n",
                id, username, password) < 0 ||
        fflush(fp) != 0) {
        flock(fd, LOCK_UN);
        fclose(fp);
        return -1;
    }

    flock(fd, LOCK_UN);
    fclose(fp);

    *new_user_id = id;
    return 1;
}

/* Registration must share the same lock as account and financial writers.
 * flock(customers.csv) alone is insufficient because other code atomically
 * replaces that pathname with rename(). */
int register_customer(const char *username,
                      const char *password,
                      int *new_user_id) {
    int bank_lock = lock_bank_transactions();
    if (bank_lock < 0) return -1;

    int result = register_customer_locked_impl(username, password, new_user_id);
    if (unlock_bank_transactions(bank_lock) != 0) {
        perror("unlock_bank_transactions after registration");
        return -1;
    }
    return result;
}
