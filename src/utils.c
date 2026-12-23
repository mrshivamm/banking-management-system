#include "utils.h"
#include "common.h"
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <errno.h>
#include <pthread.h>

void send_message(int sock, const char *msg) {
    write(sock, msg, strlen(msg));
    usleep(1000);
}

int read_input(int sock, char *buffer, int size) {
    memset(buffer, 0, size);
    int n = read(sock, buffer, size);
    if (n > 0) {
        buffer[strcspn(buffer, "\n")] = 0;
        return 1;
    }
    return 0;
}

int get_next_id_csv(const char *csv_path) {
    FILE *fp = fopen(csv_path, "r");
    if (!fp) return 1;

    char line[512];
    int max_id = 0;

    fgets(line, sizeof(line), fp);

    while (fgets(line, sizeof(line), fp)) {
        int id;
        if (sscanf(line, "%d,", &id) == 1 && id > max_id) {
            max_id = id;
        }
    }

    fclose(fp);
    return max_id + 1;
}


int lock_file(int fd, int lock_type) {
    struct flock lock;
    lock.l_type = lock_type;
    lock.l_whence = SEEK_SET;
    lock.l_start = 0;
    lock.l_len = 0;
    lock.l_pid = getpid();

    if (fcntl(fd, F_SETLKW, &lock) == -1) {
        perror("Error acquiring lock");
        return -1;
    }
    return 0;
}

int unlock_file(int fd) {
    struct flock lock;
    lock.l_type = F_UNLCK;
    lock.l_whence = SEEK_SET;
    lock.l_start = 0;
    lock.l_len = 0;
    lock.l_pid = getpid();

    if (fcntl(fd, F_SETLK, &lock) == -1) {
        perror("Error releasing lock");
        return -1;
    }
    return 0;
}

// NEW: Trim whitespace from strings
void trim_string(char *str) {
    int len = strlen(str);
    while (len > 0 && (str[len-1] == ' ' || str[len-1] == '\t' ||
                       str[len-1] == '\n' || str[len-1] == '\r')) {
        str[len-1] = '\0';
        len--;
                       }
}


/*
 * Stable inter-process lock for financial operations.
 * Lock a dedicated file that is never replaced by rename().
 * Every operation touching balances, loans, or the transaction ledger
 * must acquire this lock before reading or writing those files.
 */
/*
 * fcntl locks coordinate processes but not threads within one process.
 * This mutex serializes threads while the stable file lock serializes processes.
 */
static pthread_mutex_t bank_transaction_mutex = PTHREAD_MUTEX_INITIALIZER;

int lock_bank_transactions(void) {
    /* Keep this mutex held until unlock_bank_transactions. */
    int mutex_rc = pthread_mutex_lock(&bank_transaction_mutex);
    if (mutex_rc != 0) {
        errno = mutex_rc;
        perror("pthread_mutex_lock banking");
        return -1;
    }

    int fd = open(DATA_DIR "/banking.lock", O_CREAT | O_RDWR, 0600);
    if (fd == -1) {
        perror("open banking.lock");
        pthread_mutex_unlock(&bank_transaction_mutex);
        return -1;
    }
    if (lock_file(fd, F_WRLCK) == -1) {
        close(fd);
        pthread_mutex_unlock(&bank_transaction_mutex);
        return -1;
    }
    return fd;
}

int unlock_bank_transactions(int fd) {
    int result = 0;
    if (fd >= 0) {
        if (unlock_file(fd) == -1) result = -1;
        if (close(fd) == -1) result = -1;
        if (pthread_mutex_unlock(&bank_transaction_mutex) != 0) result = -1;
    }
    return result;
}
