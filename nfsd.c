#define _POSIX_C_SOURCE 200809L

#include "nfsd.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    bool in_use;
    int client_fd;
    char mode; /* 'R' or 'W' */
    int os_fd;
    off_t offset;
    char name[MAX_FILENAME + 1];
} client_open_file_t;

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} byte_buf_t;

nfsd_shared_state_t *nfsd_state_create(const char *root_dir) {
    if (!root_dir) {
        return NULL;
    }
    nfsd_shared_state_t *state = calloc(1, sizeof(*state));
    if (!state) {
        return NULL;
    }
    state->root_dir = strdup(root_dir);
    if (!state->root_dir) {
        free(state);
        return NULL;
    }
    state->files = calloc(MAX_TRACKED_FILES, sizeof(file_lock_entry_t));
    if (!state->files) {
        free(state->root_dir);
        free(state);
        return NULL;
    }
    state->cap_files = MAX_TRACKED_FILES;
    state->num_files = 0;
    if (pthread_mutex_init(&state->lock, NULL) != 0) {
        free(state->files);
        free(state->root_dir);
        free(state);
        return NULL;
    }
    return state;
}

void nfsd_state_destroy(nfsd_shared_state_t *state) {
    if (!state) {
        return;
    }
    pthread_mutex_destroy(&state->lock);
    free(state->files);
    free(state->root_dir);
    free(state);
}

client_thread_arg_t *client_arg_create(int client_fd, nfsd_shared_state_t *state) {
    client_thread_arg_t *arg = malloc(sizeof(*arg));
    if (!arg) {
        return NULL;
    }
    arg->client_fd = client_fd;
    arg->state = state;
    return arg;
}

static bool write_all(int fd, const void *data, size_t nbytes) {
    const uint8_t *p = (const uint8_t *)data;
    size_t sent = 0;
    while (sent < nbytes) {
        ssize_t w = write(fd, p + sent, nbytes - sent);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (w == 0) {
            return false;
        }
        sent += (size_t)w;
    }
    return true;
}

static bool send_error(int sock_fd, const char *code) {
    char msg[32];
    int n = snprintf(msg, sizeof(msg), "ER|%s|", code);
    if (n <= 0 || (size_t)n >= sizeof(msg)) {
        return false;
    }
    return write_all(sock_fd, msg, (size_t)n);
}

static bool send_ok(int sock_fd) {
    return write_all(sock_fd, "OK||", 4);
}

static bool send_tx(int sock_fd, const char *body, size_t body_len) {
    char header[64];
    int hlen = snprintf(header, sizeof(header), "TX|%zu|", body_len);
    if (hlen <= 0 || (size_t)hlen >= sizeof(header)) {
        return false;
    }
    if (!write_all(sock_fd, header, (size_t)hlen)) {
        return false;
    }
    if (body_len > 0 && !write_all(sock_fd, body, body_len)) {
        return false;
    }
    return write_all(sock_fd, "|", 1);
}

static bool buf_append(byte_buf_t *b, const char *data, size_t n) {
    if (n == 0) {
        return true;
    }
    if (b->len > SIZE_MAX - n - 1) {
        return false;
    }
    size_t needed = b->len + n + 1;
    if (needed > b->cap) {
        size_t new_cap = b->cap ? b->cap * 2 : 4096;
        while (new_cap < needed) {
            if (new_cap > SIZE_MAX / 2) {
                return false;
            }
            new_cap *= 2;
        }
        char *grown = realloc(b->buf, new_cap);
        if (!grown) {
            return false;
        }
        b->buf = grown;
        b->cap = new_cap;
    }
    memcpy(b->buf + b->len, data, n);
    b->len += n;
    b->buf[b->len] = '\0';
    return true;
}

static void buf_consume(byte_buf_t *b, size_t n) {
    if (n >= b->len) {
        b->len = 0;
        if (b->buf) {
            b->buf[0] = '\0';
        }
        return;
    }
    memmove(b->buf, b->buf + n, b->len - n);
    b->len -= n;
    b->buf[b->len] = '\0';
}

static bool parse_nonneg_size(const char *s, const char *end, size_t *out) {
    if (s >= end) {
        return false;
    }
    size_t val = 0;
    for (const char *p = s; p < end; p++) {
        if (!isdigit((unsigned char)*p)) {
            return false;
        }
        size_t digit = (size_t)(*p - '0');
        if (val > (SIZE_MAX - digit) / 10) {
            return false;
        }
        val = val * 10 + digit;
    }
    *out = val;
    return true;
}

static bool parse_nonneg_int(const char *s, const char *end, int *out) {
    size_t v = 0;
    if (!parse_nonneg_size(s, end, &v) || v > (size_t)INT_MAX) {
        return false;
    }
    *out = (int)v;
    return true;
}

static bool valid_filename(const char *name) {
    if (!name || name[0] == '\0') {
        return false;
    }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return false;
    }
    if (strchr(name, '/') != NULL) {
        return false;
    }
    if (strlen(name) > MAX_FILENAME) {
        return false;
    }
    return true;
}

static file_lock_entry_t *find_or_create_file_locked(nfsd_shared_state_t *state, const char *name) {
    for (size_t i = 0; i < state->num_files; i++) {
        if (strcmp(state->files[i].name, name) == 0) {
            return &state->files[i];
        }
    }
    if (state->num_files >= state->cap_files) {
        return NULL;
    }
    file_lock_entry_t *entry = &state->files[state->num_files];
    memset(entry, 0, sizeof(*entry));
    snprintf(entry->name, sizeof(entry->name), "%s", name);
    entry->reader_count = 0;
    entry->writer_open = false;
    state->num_files++;
    return entry;
}

static file_lock_entry_t *find_file_locked(nfsd_shared_state_t *state, const char *name) {
    for (size_t i = 0; i < state->num_files; i++) {
        if (strcmp(state->files[i].name, name) == 0) {
            return &state->files[i];
        }
    }
    return NULL;
}

static bool build_full_path(const char *root_dir, const char *name, char *out, size_t cap) {
    if (!valid_filename(name)) {
        return false;
    }
    size_t rlen = strlen(root_dir);
    bool has_slash = (rlen > 0 && root_dir[rlen - 1] == '/');
    int n = has_slash
        ? snprintf(out, cap, "%s%s", root_dir, name)
        : snprintf(out, cap, "%s/%s", root_dir, name);
    return (n > 0 && (size_t)n < cap);
}

static void close_client_slot_locked(client_open_file_t *slot, nfsd_shared_state_t *state) {
    if (!slot->in_use) {
        return;
    }
    file_lock_entry_t *f = find_file_locked(state, slot->name);
    if (f) {
        if (slot->mode == 'R') {
            if (f->reader_count > 0) {
                f->reader_count--;
            }
        } else if (slot->mode == 'W') {
            f->writer_open = false;
        }
    }
    if (slot->os_fd >= 0) {
        close(slot->os_fd);
    }
    memset(slot, 0, sizeof(*slot));
    slot->os_fd = -1;
}

static void cleanup_all_client_files(client_open_file_t *client_files, nfsd_shared_state_t *state) {
    pthread_mutex_lock(&state->lock);
    for (size_t i = 0; i < MAX_OPEN_PER_CLIENT; i++) {
        if (client_files[i].in_use) {
            close_client_slot_locked(&client_files[i], state);
        }
    }
    pthread_mutex_unlock(&state->lock);
}

static bool handle_li(int sock_fd, nfsd_shared_state_t *state) {
    DIR *dir = opendir(state->root_dir);
    if (!dir) {
        return send_error(sock_fd, "10");
    }

    byte_buf_t out = {0};
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        if (strchr(ent->d_name, '/') != NULL) {
            continue;
        }

        char path[PATH_MAX];
        if (!build_full_path(state->root_dir, ent->d_name, path, sizeof(path))) {
            continue;
        }
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }

        char status = ' ';
        pthread_mutex_lock(&state->lock);
        file_lock_entry_t *f = find_file_locked(state, ent->d_name);
        if (f) {
            if (f->writer_open) {
                status = 'w';
            } else if (f->reader_count > 0) {
                status = 'r';
            }
        }
        pthread_mutex_unlock(&state->lock);

        char line[MAX_FILENAME + 8];
        int llen = snprintf(line, sizeof(line), "%c %s\n", status, ent->d_name);
        if (llen <= 0 || !buf_append(&out, line, (size_t)llen)) {
            closedir(dir);
            free(out.buf);
            return send_error(sock_fd, "00");
        }
    }
    closedir(dir);

    bool ok = send_tx(sock_fd, out.buf ? out.buf : "", out.len);
    free(out.buf);
    return ok;
}

static bool handle_op(
    int sock_fd,
    nfsd_shared_state_t *state,
    client_open_file_t *client_files,
    const char *mode_s, const char *mode_e,
    const char *fd_s, const char *fd_e,
    const char *name) {
    if (mode_e - mode_s != 1 || (*mode_s != 'R' && *mode_s != 'W')) {
        return send_error(sock_fd, "01");
    }
    char mode = *mode_s;

    int cfd = -1;
    if (!parse_nonneg_int(fd_s, fd_e, &cfd)) {
        return send_error(sock_fd, "01");
    }

    if (!valid_filename(name)) {
        return send_error(sock_fd, "01");
    }

    char path[PATH_MAX];
    if (!build_full_path(state->root_dir, name, path, sizeof(path))) {
        return send_error(sock_fd, "01");
    }

    pthread_mutex_lock(&state->lock);

    for (size_t i = 0; i < MAX_OPEN_PER_CLIENT; i++) {
        if (client_files[i].in_use && client_files[i].client_fd == cfd) {
            pthread_mutex_unlock(&state->lock);
            return send_error(sock_fd, "01");
        }
    }

    int free_idx = -1;
    for (size_t i = 0; i < MAX_OPEN_PER_CLIENT; i++) {
        if (!client_files[i].in_use) {
            free_idx = (int)i;
            break;
        }
    }
    if (free_idx < 0) {
        pthread_mutex_unlock(&state->lock);
        return send_error(sock_fd, "00");
    }

    file_lock_entry_t *f = find_file_locked(state, name);

    if (mode == 'R') {
        if (f && f->writer_open) {
            pthread_mutex_unlock(&state->lock);
            return send_error(sock_fd, "14");
        }
        int os_fd = open(path, O_RDONLY);
        if (os_fd < 0) {
            const char *err = (errno == ENOENT) ? "11" : "10";
            pthread_mutex_unlock(&state->lock);
            return send_error(sock_fd, err);
        }
        f = find_or_create_file_locked(state, name);
        if (!f) {
            close(os_fd);
            pthread_mutex_unlock(&state->lock);
            return send_error(sock_fd, "00");
        }
        f->reader_count++;

        client_files[free_idx].in_use = true;
        client_files[free_idx].client_fd = cfd;
        client_files[free_idx].mode = 'R';
        client_files[free_idx].os_fd = os_fd;
        client_files[free_idx].offset = 0;
        snprintf(client_files[free_idx].name, sizeof(client_files[free_idx].name), "%s", name);

        pthread_mutex_unlock(&state->lock);
        return send_ok(sock_fd);
    } else {
        if (f) {
            if (f->writer_open) {
                pthread_mutex_unlock(&state->lock);
                return send_error(sock_fd, "14");
            }
            if (f->reader_count > 0) {
                pthread_mutex_unlock(&state->lock);
                return send_error(sock_fd, "13");
            }
        }
        int os_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (os_fd < 0) {
            pthread_mutex_unlock(&state->lock);
            return send_error(sock_fd, "10");
        }
        f = find_or_create_file_locked(state, name);
        if (!f) {
            close(os_fd);
            pthread_mutex_unlock(&state->lock);
            return send_error(sock_fd, "00");
        }
        f->writer_open = true;

        client_files[free_idx].in_use = true;
        client_files[free_idx].client_fd = cfd;
        client_files[free_idx].mode = 'W';
        client_files[free_idx].os_fd = os_fd;
        client_files[free_idx].offset = 0;
        snprintf(client_files[free_idx].name, sizeof(client_files[free_idx].name), "%s", name);

        pthread_mutex_unlock(&state->lock);
        return send_ok(sock_fd);
    }
}

static bool handle_cl(
    int sock_fd,
    nfsd_shared_state_t *state,
    client_open_file_t *client_files,
    const char *fd_s, const char *fd_e) {
    int cfd = -1;
    if (!parse_nonneg_int(fd_s, fd_e, &cfd)) {
        return send_error(sock_fd, "01");
    }

    pthread_mutex_lock(&state->lock);
    for (size_t i = 0; i < MAX_OPEN_PER_CLIENT; i++) {
        if (client_files[i].in_use && client_files[i].client_fd == cfd) {
            close_client_slot_locked(&client_files[i], state);
            pthread_mutex_unlock(&state->lock);
            return send_ok(sock_fd);
        }
    }
    pthread_mutex_unlock(&state->lock);
    return send_error(sock_fd, "12");
}

static bool handle_re(
    int sock_fd,
    nfsd_shared_state_t *state,
    client_open_file_t *client_files,
    const char *fd_s, const char *fd_e,
    const char *len_s, const char *len_e) {
    int cfd = -1;
    size_t req_len = 0;
    if (!parse_nonneg_int(fd_s, fd_e, &cfd) || !parse_nonneg_size(len_s, len_e, &req_len)) {
        return send_error(sock_fd, "01");
    }

    pthread_mutex_lock(&state->lock);
    client_open_file_t *slot = NULL;
    for (size_t i = 0; i < MAX_OPEN_PER_CLIENT; i++) {
        if (client_files[i].in_use && client_files[i].client_fd == cfd) {
            slot = &client_files[i];
            break;
        }
    }
    if (!slot) {
        pthread_mutex_unlock(&state->lock);
        return send_error(sock_fd, "12");
    }
    if (slot->mode != 'R') {
        pthread_mutex_unlock(&state->lock);
        return send_error(sock_fd, "12");
    }

    if (req_len == 0) {
        pthread_mutex_unlock(&state->lock);
        return send_tx(sock_fd, "", 0);
    }

    char *buf = malloc(req_len);
    if (!buf) {
        pthread_mutex_unlock(&state->lock);
        return send_error(sock_fd, "00");
    }

    size_t total_read = 0;
    while (total_read < req_len) {
        ssize_t r = pread(slot->os_fd, buf + total_read, req_len - total_read, slot->offset);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            free(buf);
            pthread_mutex_unlock(&state->lock);
            return send_error(sock_fd, "10");
        }
        if (r == 0) {
            break;
        }
        total_read += (size_t)r;
        slot->offset += r;
    }

    pthread_mutex_unlock(&state->lock);

    bool ok = send_tx(sock_fd, buf, total_read);
    free(buf);
    return ok;
}

static int process_buffer_frame(
    int sock_fd,
    nfsd_shared_state_t *state,
    client_open_file_t *client_files,
    byte_buf_t *in) {
    if (in->len < 2) {
        return 0;
    }

    if (in->buf[0] == 'W' && in->buf[1] == 'R') {
        if (in->len < 3) {
            return 0;
        }
        if (in->buf[2] != '|') {
            buf_consume(in, 3);
            return send_error(sock_fd, "01") ? 1 : -1;
        }
        const char *fd_start = in->buf + 3;
        const char *fd_bar = memchr(fd_start, '|', (size_t)((in->buf + in->len) - fd_start));
        if (!fd_bar) {
            return 0;
        }
        const char *len_start = fd_bar + 1;
        const char *len_bar = memchr(len_start, '|', (size_t)((in->buf + in->len) - len_start));
        if (!len_bar) {
            return 0;
        }
        size_t payload_len = 0;
        if (!parse_nonneg_size(len_start, len_bar, &payload_len) || payload_len > MAX_WR_BODY_BYTES) {
            buf_consume(in, (size_t)((len_bar - in->buf) + 1));
            return send_error(sock_fd, "01") ? 1 : -1;
        }
        const char *payload_start = len_bar + 1;
        size_t frame_no_endbar = (size_t)(payload_start - in->buf) + payload_len;
        if (in->len < frame_no_endbar + 1) {
            return 0;
        }
        if (in->buf[frame_no_endbar] != '|') {
            buf_consume(in, frame_no_endbar + 1);
            return send_error(sock_fd, "01") ? 1 : -1;
        }

        int cfd = -1;
        bool fd_ok = parse_nonneg_int(fd_start, fd_bar, &cfd);
        char *payload_copy = NULL;
        if (payload_len > 0) {
            payload_copy = malloc(payload_len);
            if (!payload_copy) {
                buf_consume(in, frame_no_endbar + 1);
                return send_error(sock_fd, "00") ? 1 : -1;
            }
            memcpy(payload_copy, payload_start, payload_len);
        }
        buf_consume(in, frame_no_endbar + 1);

        if (!fd_ok) {
            free(payload_copy);
            return send_error(sock_fd, "01") ? 1 : -1;
        }

        pthread_mutex_lock(&state->lock);
        client_open_file_t *slot = NULL;
        for (size_t i = 0; i < MAX_OPEN_PER_CLIENT; i++) {
            if (client_files[i].in_use && client_files[i].client_fd == cfd) {
                slot = &client_files[i];
                break;
            }
        }
        if (!slot) {
            pthread_mutex_unlock(&state->lock);
            free(payload_copy);
            return send_error(sock_fd, "12") ? 1 : -1;
        }
        if (slot->mode != 'W') {
            pthread_mutex_unlock(&state->lock);
            free(payload_copy);
            return send_error(sock_fd, "12") ? 1 : -1;
        }

        size_t written = 0;
        bool write_ok = true;
        while (written < payload_len) {
            ssize_t w = pwrite(slot->os_fd, payload_copy + written, payload_len - written, slot->offset);
            if (w < 0) {
                if (errno == EINTR) {
                    continue;
                }
                write_ok = false;
                break;
            }
            written += (size_t)w;
            slot->offset += w;
        }
        pthread_mutex_unlock(&state->lock);
        free(payload_copy);

        if (!write_ok) {
            return send_error(sock_fd, "10") ? 1 : -1;
        }
        return send_ok(sock_fd) ? 1 : -1;
    }

    const char *b1 = memchr(in->buf, '|', in->len);
    if (!b1) {
        return 0;
    }

    size_t op_len = (size_t)(b1 - in->buf);
    if (op_len == 2 && strncmp(in->buf, "LI", 2) == 0) {
        buf_consume(in, (size_t)((b1 - in->buf) + 1));
        return handle_li(sock_fd, state) ? 1 : -1;
    }

    if (op_len == 2 && strncmp(in->buf, "OP", 2) == 0) {
        const char *p1 = b1 + 1;
        const char *b2 = memchr(p1, '|', (size_t)((in->buf + in->len) - p1));
        if (!b2) return 0;
        const char *p2 = b2 + 1;
        const char *b3 = memchr(p2, '|', (size_t)((in->buf + in->len) - p2));
        if (!b3) return 0;
        const char *p3 = b3 + 1;
        const char *b4 = memchr(p3, '|', (size_t)((in->buf + in->len) - p3));
        if (!b4) return 0;

        size_t nlen = (size_t)(b4 - p3);
        char name[MAX_FILENAME + 1];
        bool name_ok = (nlen <= MAX_FILENAME);
        if (name_ok) {
            memcpy(name, p3, nlen);
            name[nlen] = '\0';
        }

        char mode_buf[4];
        size_t mlen = (size_t)(b2 - p1);
        if (mlen < sizeof(mode_buf)) {
            memcpy(mode_buf, p1, mlen);
            mode_buf[mlen] = '\0';
        } else {
            mode_buf[0] = '\0';
        }

        char fd_buf[32];
        size_t flen = (size_t)(b3 - p2);
        if (flen < sizeof(fd_buf)) {
            memcpy(fd_buf, p2, flen);
            fd_buf[flen] = '\0';
        } else {
            fd_buf[0] = '\0';
        }

        buf_consume(in, (size_t)((b4 - in->buf) + 1));

        if (!name_ok || mlen == 0 || flen == 0) {
            return send_error(sock_fd, "01") ? 1 : -1;
        }
        return handle_op(
            sock_fd, state, client_files,
            mode_buf, mode_buf + mlen,
            fd_buf, fd_buf + flen,
            name) ? 1 : -1;
    }

    if (op_len == 2 && strncmp(in->buf, "CL", 2) == 0) {
        const char *p1 = b1 + 1;
        const char *b2 = memchr(p1, '|', (size_t)((in->buf + in->len) - p1));
        if (!b2) return 0;

        char fd_buf[32];
        size_t flen = (size_t)(b2 - p1);
        if (flen >= sizeof(fd_buf)) {
            buf_consume(in, (size_t)((b2 - in->buf) + 1));
            return send_error(sock_fd, "01") ? 1 : -1;
        }
        memcpy(fd_buf, p1, flen);
        fd_buf[flen] = '\0';
        buf_consume(in, (size_t)((b2 - in->buf) + 1));

        return handle_cl(sock_fd, state, client_files, fd_buf, fd_buf + flen) ? 1 : -1;
    }

    if (op_len == 2 && strncmp(in->buf, "RE", 2) == 0) {
        const char *p1 = b1 + 1;
        const char *b2 = memchr(p1, '|', (size_t)((in->buf + in->len) - p1));
        if (!b2) return 0;
        const char *p2 = b2 + 1;
        const char *b3 = memchr(p2, '|', (size_t)((in->buf + in->len) - p2));
        if (!b3) return 0;

        char fd_buf[32];
        char len_buf[32];
        size_t flen = (size_t)(b2 - p1);
        size_t llen = (size_t)(b3 - p2);
        if (flen >= sizeof(fd_buf) || llen >= sizeof(len_buf)) {
            buf_consume(in, (size_t)((b3 - in->buf) + 1));
            return send_error(sock_fd, "01") ? 1 : -1;
        }
        memcpy(fd_buf, p1, flen);
        fd_buf[flen] = '\0';
        memcpy(len_buf, p2, llen);
        len_buf[llen] = '\0';
        buf_consume(in, (size_t)((b3 - in->buf) + 1));

        return handle_re(sock_fd, state, client_files, fd_buf, fd_buf + flen, len_buf, len_buf + llen) ? 1 : -1;
    }

    buf_consume(in, (size_t)((b1 - in->buf) + 1));
    return send_error(sock_fd, "01") ? 1 : -1;
}

void *handle_client_connection(void *arg) {
    client_thread_arg_t *targ = (client_thread_arg_t *)arg;
    int sock_fd = targ->client_fd;
    nfsd_shared_state_t *state = targ->state;
    free(targ);

    client_open_file_t client_files[MAX_OPEN_PER_CLIENT];
    for (size_t i = 0; i < MAX_OPEN_PER_CLIENT; i++) {
        memset(&client_files[i], 0, sizeof(client_files[i]));
        client_files[i].os_fd = -1;
    }

    byte_buf_t in = {0};
    char chunk[READ_CHUNK_SIZE];

    for (;;) {
        ssize_t r = read(sock_fd, chunk, sizeof(chunk));
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (r == 0) {
            break;
        }

        if (!buf_append(&in, chunk, (size_t)r)) {
            send_error(sock_fd, "00");
            break;
        }

        bool fatal = false;
        for (;;) {
            int step = process_buffer_frame(sock_fd, state, client_files, &in);
            if (step == 0) {
                break;
            }
            if (step < 0) {
                fatal = true;
                break;
            }
        }
        if (fatal) {
            break;
        }
    }

    cleanup_all_client_files(client_files, state);
    free(in.buf);
    close(sock_fd);
    return NULL;
}