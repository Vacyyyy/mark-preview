#define _GNU_SOURCE
#include "ipc.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef VIEWER_PATH
#error "VIEWER_PATH must be defined"
#endif

static void print_help(void) {
    puts("Usage: mark-preview [OPTIONS] [FILE]\n"
         "\n"
         "Options:\n"
         "  -h, --help        show this help\n"
         "  -V, --version     print version and exit\n"
         "      --daemon      run pre-warmed background viewer daemon\n"
         "      --standalone  open directly without using the daemon");
}

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int write_all_deadline(int fd, const void* buf, size_t len, long deadline_ms) {
    const unsigned char* p = (const unsigned char*)buf;
    size_t sent = 0;
    while (sent < len) {
        long rem = deadline_ms - now_ms();
        if (rem <= 0) return -1;
        struct pollfd pfd = { .fd = fd, .events = POLLOUT };
        int pr = poll(&pfd, 1, (int)rem);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pr == 0) return -1;
        ssize_t n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

// Returns: 0 on full read, 1 on timeout, -1 on EOF/error.
static int read_all_deadline(int fd, void* buf, size_t len, long deadline_ms) {
    unsigned char* p = (unsigned char*)buf;
    size_t got = 0;
    while (got < len) {
        long rem = deadline_ms - now_ms();
        if (rem <= 0) return 1;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, (int)rem);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pr == 0) return 1;
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return -1;
        }
        if (n == 0) return -1;
        got += (size_t)n;
    }
    return 0;
}

enum DaemonResult {
    DAEMON_ACKED = 0,       // Daemon accepted and queued request -> exit 0.
    DAEMON_FALLBACK = -1,   // Daemon unavailable, rejected ("NO"), or closed before ACK -> run standalone.
    DAEMON_TIMEOUT = 1      // Frame sent to live daemon, ACK timed out -> avoid duplicate window, report error.
};

static enum DaemonResult try_open_via_daemon(const char* abs_path) {
    char dir[PATH_MAX];
    char sock_path[sizeof(((struct sockaddr_un*)0)->sun_path)];
    if (mp_socket_paths(dir, sizeof(dir), sock_path, sizeof(sock_path), NULL, 0) != 0) {
        return DAEMON_FALLBACK;
    }
    if (mp_verify_socket_dir(dir, 0) != 0) {
        return DAEMON_FALLBACK;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return DAEMON_FALLBACK;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);

    int rc = connect(fd, (struct sockaddr*)&addr, sizeof(addr));
    if (rc != 0) {
        if (errno != EINPROGRESS) {
            close(fd);
            return DAEMON_FALLBACK;
        }
        struct pollfd pfd = { .fd = fd, .events = POLLOUT };
        int pr = poll(&pfd, 1, 250);
        int so_err = 0;
        socklen_t slen = sizeof(so_err);
        if (pr <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
            close(fd);
            return DAEMON_FALLBACK;
        }
    }

    // Authenticate the daemon peer before transmitting activation tokens or paths.
    struct ucred cred;
    socklen_t clen = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0 ||
        cred.uid != geteuid()) {
        close(fd);
        return DAEMON_FALLBACK;
    }

    const char* token = getenv("XDG_ACTIVATION_TOKEN");
    if (!token || !token[0]) token = getenv("DESKTOP_STARTUP_ID");
    if (!token) token = "";
    if (!abs_path) abs_path = "";

    size_t tok_len = strlen(token);
    size_t path_len = strlen(abs_path);
    // Payload: "OPEN\0<token>\0<path>\0"
    size_t payload_len = 5 + tok_len + 1 + path_len + 1;
    if (payload_len > MP_IPC_MAX_MSG) {
        close(fd);
        return DAEMON_FALLBACK;
    }

    unsigned char* frame = (unsigned char*)malloc(4 + payload_len);
    if (!frame) {
        close(fd);
        return DAEMON_FALLBACK;
    }
    uint32_t plen32 = (uint32_t)payload_len;
    memcpy(frame, &plen32, 4);
    unsigned char* w = frame + 4;
    memcpy(w, "OPEN", 5); w += 5;
    memcpy(w, token, tok_len + 1); w += tok_len + 1;
    memcpy(w, abs_path, path_len + 1);

    int ok = write_all_deadline(fd, frame, 4 + payload_len, now_ms() + 250);
    free(frame);
    if (ok != 0) {
        close(fd);
        return DAEMON_FALLBACK;
    }

    char reply[2] = {0, 0};
    int rr = read_all_deadline(fd, reply, sizeof(reply), now_ms() + 1500);
    close(fd);
    if (rr == 0 && reply[0] == 'O' && reply[1] == 'K') {
        return DAEMON_ACKED;
    }
    if (rr == 1) {
        // Request is buffered on a live authenticated daemon; suppress duplicate fallback.
        return DAEMON_TIMEOUT;
    }
    // Explicit "NO" rejection or EOF without ACK: fall back cleanly to standalone.
    return DAEMON_FALLBACK;
}

int main(int argc, char** argv) {
    bool standalone = false;
    bool daemon_mode = false;
    const char* file_arg = NULL;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-V") == 0 || strcmp(argv[i], "--version") == 0) {
            printf("mark-preview %s\n", MP_VERSION);
            return 0;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_help();
            return 0;
        } else if (strcmp(argv[i], "--daemon") == 0) {
            daemon_mode = true;
        } else if (strcmp(argv[i], "--standalone") == 0) {
            standalone = true;
        } else if (strcmp(argv[i], "--") == 0) {
            if (i + 1 < argc && !file_arg) file_arg = argv[i + 1];
            break;
        } else if (argv[i][0] == '-' && argv[i][1] != '\0') {
            fprintf(stderr, "mark-preview: unknown option: %s\n", argv[i]);
            return 2;
        } else if (!file_arg) {
            file_arg = argv[i];
        }
    }

    if (daemon_mode) {
        char* vargv[] = { (char*)VIEWER_PATH, (char*)"--daemon", NULL };
        execv(VIEWER_PATH, vargv);
        perror("mark-preview: execv viewer");
        return 127;
    }

    char resolved[PATH_MAX];
    const char* abs_path = "";
    bool can_use_daemon = !standalone;
    if (file_arg && file_arg[0]) {
        if (file_arg[0] == '/') {
            abs_path = file_arg;
        } else {
            char cwd[PATH_MAX];
            if (getcwd(cwd, sizeof(cwd)) != NULL) {
                int n = snprintf(resolved, sizeof(resolved), "%s/%s", cwd, file_arg);
                if (n > 0 && (size_t)n < sizeof(resolved)) {
                    abs_path = resolved;
                } else {
                    abs_path = file_arg;
                    can_use_daemon = false;
                }
            } else {
                abs_path = file_arg;
                can_use_daemon = false;
            }
        }
    }

    if (can_use_daemon) {
        enum DaemonResult dr = try_open_via_daemon(abs_path);
        if (dr == DAEMON_ACKED) return 0;
        if (dr == DAEMON_TIMEOUT) {
            fprintf(stderr, "mark-preview: daemon busy (request queued, acknowledgement timed out)\n");
            return 1;
        }
    }

    // Cold-start / rejection fallback: exec the GTK3+WebKit viewer directly.
    char* vargv[4];
    int k = 0;
    vargv[k++] = (char*)VIEWER_PATH;
    if (standalone) vargv[k++] = (char*)"--standalone";
    if (abs_path[0]) vargv[k++] = (char*)abs_path;
    vargv[k] = NULL;
    execv(VIEWER_PATH, vargv);
    perror("mark-preview: execv viewer");
    return 127;
}
