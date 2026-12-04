#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct {
    const char *host;
    const char *port;
    int id;
    int failures;
} reader_arg_t;

static int connect_tcp(const char *host, const char *port) {
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    int rc = getaddrinfo(host, port, &hints, &res);
    if (rc != 0) {
        fprintf(stderr, "getaddrinfo(%s:%s): %s\n", host, port, gai_strerror(rc));
        return -1;
    }

    int fd = -1;
    for (struct addrinfo *p = res; p != NULL; p = p->ai_next) {
        fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0) {
            continue;
        }
        if (connect(fd, p->ai_addr, p->ai_addrlen) == 0) {
            break;
        }
        close(fd);
        fd = -1;
    }

    freeaddrinfo(res);
    return fd;
}

static bool write_all(int fd, const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = write(fd, p + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        sent += (size_t)n;
    }
    return true;
}

static bool read_line_or_frame(int fd, char *out, size_t cap, size_t *out_len) {
    size_t used = 0;
    while (used + 1 < cap) {
        char c;
        ssize_t n = read(fd, &c, 1);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            break;
        }
        out[used++] = c;
        if (strcmp(out, "OK||") == 0) {
            break;
        }
        if (used >= 5 && strncmp(out, "ER|", 3) == 0 && c == '|') {
            break;
        }
        if (used >= 4 && strncmp(out, "TX|", 3) == 0 && c == '|') {
            /* If we already have TX|<len>|<body>|, stop once total length matches */
            const char *first_bar = strchr(out, '|');
            const char *second_bar = first_bar ? strchr(first_bar + 1, '|') : NULL;
            if (first_bar && second_bar) {
                size_t body_len = strtoul(first_bar + 1, NULL, 10);
                const char *body_start = second_bar + 1;
                size_t have_body = (size_t)((out + used) - body_start);
                if (have_body == body_len + 1 && out[used - 1] == '|') {
                    break;
                }
            }
        }
    }
    out[used] = '\0';
    if (out_len) {
        *out_len = used;
    }
    return used > 0;
}

static bool expect_reply(int fd, const char *send_msg, const char *expected_exact, const char *label) {
    if (!write_all(fd, send_msg, strlen(send_msg))) {
        fprintf(stderr, "[FAIL] %s: write failed\n", label);
        return false;
    }
    char resp[4096];
    size_t rlen = 0;
    if (!read_line_or_frame(fd, resp, sizeof(resp), &rlen)) {
        fprintf(stderr, "[FAIL] %s: read failed\n", label);
        return false;
    }
    if (strcmp(resp, expected_exact) != 0) {
        fprintf(stderr, "[FAIL] %s: got '%s', expected '%s'\n", label, resp, expected_exact);
        return false;
    }
    printf("[PASS] %s -> %s\n", label, resp);
    return true;
}

static void *concurrent_reader_worker(void *arg) {
    reader_arg_t *rarg = (reader_arg_t *)arg;
    int fd = connect_tcp(rarg->host, rarg->port);
    if (fd < 0) {
        rarg->failures++;
        return NULL;
    }

    char label[128];
    snprintf(label, sizeof(label), "concurrent reader #%d open", rarg->id);
    if (!expect_reply(fd, "OP|R|10|hello.txt|", "OK||", label)) {
        rarg->failures++;
        close(fd);
        return NULL;
    }

    snprintf(label, sizeof(label), "concurrent reader #%d read", rarg->id);
    if (!expect_reply(fd, "RE|10|5|", "TX|5|hello|", label)) {
        rarg->failures++;
        close(fd);
        return NULL;
    }

    snprintf(label, sizeof(label), "concurrent reader #%d close", rarg->id);
    if (!expect_reply(fd, "CL|10|", "OK||", label)) {
        rarg->failures++;
    }

    close(fd);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "Usage: %s <host> <port>\n", argv[0]);
        return EXIT_FAILURE;
    }

    const char *host = argv[1];
    const char *port = argv[2];
    int failures = 0;

    int fd1 = connect_tcp(host, port);
    if (fd1 < 0) {
        return EXIT_FAILURE;
    }

    /* 1. List directory */
    if (!write_all(fd1, "LI|", 3)) {
        failures++;
    } else {
        char buf[4096];
        size_t n = 0;
        if (read_line_or_frame(fd1, buf, sizeof(buf), &n)) {
            printf("[PASS] LI response: %s\n", buf);
        } else {
            fprintf(stderr, "[FAIL] LI response read failed\n");
            failures++;
        }
    }

    /* 2. Open non-existent file for reading -> ER|11| */
    if (!expect_reply(fd1, "OP|R|1|does_not_exist.txt|", "ER|11|", "open missing file for R")) {
        failures++;
    }

    /* 3. Open hello.txt for reading, read partial & EOF */
    if (!expect_reply(fd1, "OP|R|1|hello.txt|", "OK||", "open hello.txt for R (fd 1)")) {
        failures++;
    }
    if (!expect_reply(fd1, "RE|1|5|", "TX|5|hello|", "read first 5 bytes of hello.txt")) {
        failures++;
    }

    /* 4. Simultaneous second open for writing on hello.txt while reader active -> ER|13| */
    int fd2 = connect_tcp(host, port);
    if (fd2 < 0) {
        failures++;
    } else {
        if (!expect_reply(fd2, "OP|W|1|hello.txt|", "ER|13|", "writer blocked while reader active")) {
            failures++;
        }
        /* Second concurrent reader should succeed */
        if (!expect_reply(fd2, "OP|R|2|hello.txt|", "OK||", "second concurrent reader on hello.txt")) {
            failures++;
        }
        if (!expect_reply(fd2, "CL|2|", "OK||", "close second reader fd 2")) {
            failures++;
        }
        close(fd2);
    }

    /* 5. Close first reader and test WR + RE on a dedicated test file */
    if (!expect_reply(fd1, "CL|1|", "OK||", "close first reader fd 1")) {
        failures++;
    }
    if (!expect_reply(fd1, "OP|W|3|scratch.txt|", "OK||", "open scratch.txt for W (fd 3)")) {
        failures++;
    }
    if (!expect_reply(fd1, "WR|3|6|abcdef|", "OK||", "write 6 bytes to scratch.txt")) {
        failures++;
    }
    if (!expect_reply(fd1, "CL|3|", "OK||", "close writer fd 3")) {
        failures++;
    }
    if (!expect_reply(fd1, "OP|R|4|scratch.txt|", "OK||", "open scratch.txt for R (fd 4)")) {
        failures++;
    }
    if (!expect_reply(fd1, "RE|4|10|", "TX|6|abcdef|", "read scratch.txt contents")) {
        failures++;
    }
    if (!expect_reply(fd1, "RE|4|10|", "TX|0||", "read scratch.txt at EOF")) {
        failures++;
    }
    if (!expect_reply(fd1, "CL|4|", "OK||", "close reader fd 4")) {
        failures++;
    }
    if (!expect_reply(fd1, "CL|4|", "ER|12|", "close already-closed fd 4")) {
        failures++;
    }
    if (!expect_reply(fd1, "BADMSG|", "ER|01|", "malformed message")) {
        failures++;
    }

    close(fd1);

    /* 6. Concurrent reader threads */
    pthread_t th[3];
    reader_arg_t rargs[3];
    for (int i = 0; i < 3; i++) {
        rargs[i].host = host;
        rargs[i].port = port;
        rargs[i].id = i + 1;
        rargs[i].failures = 0;
        pthread_create(&th[i], NULL, concurrent_reader_worker, &rargs[i]);
    }
    for (int i = 0; i < 3; i++) {
        pthread_join(th[i], NULL);
        failures += rargs[i].failures;
    }

    if (failures == 0) {
        printf("ALL TESTS PASSED\n");
        return EXIT_SUCCESS;
    }
    fprintf(stderr, "%d TEST(S) FAILED\n", failures);
    return EXIT_FAILURE;
}//
// Created by maksym on 12/4/26.
//
