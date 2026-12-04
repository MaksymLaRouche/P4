#define _POSIX_C_SOURCE 200809L

#include "nfsd.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define LISTEN_BACKLOG 64

static bool parse_port(const char *arg, uint16_t *out_port) {
    if (!arg || *arg == '\0') {
        return false;
    }
    errno = 0;
    char *end = NULL;
    long val = strtol(arg, &end, 10);
    if (errno != 0 || end == arg || *end != '\0' || val <= 0 || val > 65535) {
        return false;
    }
    *out_port = (uint16_t)val;
    return true;
}

static bool directory_exists(const char *path) {
    if (!path || *path == '\0') {
        return false;
    }
    struct stat st;
    return (stat(path, &st) == 0 && S_ISDIR(st.st_mode));
}

static int create_listening_socket(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }

    int reuse = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0) {
        perror("setsockopt");
        close(fd);
        return -1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(fd);
        return -1;
    }

    if (listen(fd, LISTEN_BACKLOG) < 0) {
        perror("listen");
        close(fd);
        return -1;
    }

    return fd;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "Usage: %s <port> <directory>\n", argv[0]);
        return EXIT_FAILURE;
    }

    uint16_t port = 0;
    if (!parse_port(argv[1], &port)) {
        fprintf(stderr, "Error: invalid port '%s'\n", argv[1]);
        return EXIT_FAILURE;
    }

    if (!directory_exists(argv[2])) {
        fprintf(stderr, "Error: invalid directory '%s'\n", argv[2]);
        return EXIT_FAILURE;
    }

    signal(SIGPIPE, SIG_IGN);

    int listen_fd = create_listening_socket(port);
    if (listen_fd < 0) {
        return EXIT_FAILURE;
    }

    nfsd_shared_state_t *state = nfsd_state_create(argv[2]);
    if (!state) {
        fprintf(stderr, "Error: failed to initialize server state\n");
        close(listen_fd);
        return EXIT_FAILURE;
    }

    printf("nfsd listening on port %u with root directory '%s'\n", port, argv[2]);
    fflush(stdout);

    for (;;) {
        int client_fd = accept(listen_fd, NULL, NULL);
        if (client_fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("accept");
            break;
        }

        client_thread_arg_t *arg = client_arg_create(client_fd, state);
        if (!arg) {
            close(client_fd);
            continue;
        }

        pthread_t tid;
        int rc = pthread_create(&tid, NULL, handle_client_connection, arg);
        if (rc != 0) {
            fprintf(stderr, "pthread_create failed: %s\n", strerror(rc));
            close(client_fd);
            free(arg);
            continue;
        }
        pthread_detach(tid);
    }

    close(listen_fd);
    nfsd_state_destroy(state);
    return EXIT_SUCCESS;
}