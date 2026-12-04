#ifndef NFSD_H
#define NFSD_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#define MAX_FILENAME 255
#define MAX_OPEN_PER_CLIENT 64
#define MAX_TRACKED_FILES 1024
#define READ_CHUNK_SIZE 4096
#define MAX_WR_BODY_BYTES (16 * 1024 * 1024)

typedef struct {
    char name[MAX_FILENAME + 1];
    int reader_count;
    bool writer_open;
} file_lock_entry_t;

typedef struct {
    char *root_dir;
    pthread_mutex_t lock;
    file_lock_entry_t *files;
    size_t num_files;
    size_t cap_files;
} nfsd_shared_state_t;

typedef struct {
    int client_fd;
    nfsd_shared_state_t *state;
} client_thread_arg_t;

nfsd_shared_state_t *nfsd_state_create(const char *root_dir);
void nfsd_state_destroy(nfsd_shared_state_t *state);
client_thread_arg_t *client_arg_create(int client_fd, nfsd_shared_state_t *state);
void *handle_client_connection(void *arg);

#endif /* NFSD_H */