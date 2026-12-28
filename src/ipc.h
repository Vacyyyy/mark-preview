#ifndef MARK_PREVIEW_IPC_H
#define MARK_PREVIEW_IPC_H

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MP_VERSION "0.2.0"
#define MP_IPC_MAX_MSG 16384u

static inline uint64_t mp_fnv1a(const char* s) {
    uint64_t h = 14695981039346656037ULL;
    for (const unsigned char* p = (const unsigned char*)s; *p; ++p) {
        h ^= (uint64_t)(*p);
        h *= 1099511628211ULL;
    }
    return h;
}

// Determine whether GTK3 will pick Wayland or X11 given GDK_BACKEND preference list.
static inline int mp_prefers_wayland(const char* backend,
                                     const char* wayland,
                                     const char* x11) {
    int has_wl = wayland && wayland[0];
    int has_x11 = x11 && x11[0];
    if (!backend || !backend[0]) {
        return has_wl ? 1 : 0;
    }
    const char* p = backend;
    while (*p) {
        while (*p == ',' || *p == ' ' || *p == '\t') ++p;
        const char* start = p;
        while (*p && *p != ',' && *p != ' ' && *p != '\t') ++p;
        size_t len = (size_t)(p - start);
        if (len == 7 && strncmp(start, "wayland", 7) == 0 && has_wl) return 1;
        if (len == 3 && strncmp(start, "x11", 3) == 0 && has_x11) return 0;
        if (len == 1 && start[0] == '*') return has_wl ? 1 : 0;
    }
    return has_wl ? 1 : 0;
}

// Compute private per-user, per-display socket dir, socket path, and lock path under XDG_RUNTIME_DIR.
// Returns 0 on success, -1 if XDG_RUNTIME_DIR is unavailable or paths overflow.
static inline int mp_socket_paths(char* dir_out, size_t dir_cap,
                                  char* sock_out, size_t sock_cap,
                                  char* lock_out, size_t lock_cap) {
    const char* runtime = getenv("XDG_RUNTIME_DIR");
    if (!runtime || runtime[0] != '/') return -1;

    const char* backend = getenv("GDK_BACKEND");
    const char* wayland = getenv("WAYLAND_DISPLAY");
    const char* x11 = getenv("DISPLAY");

    char key[256];
    int kn = 0;
    if (mp_prefers_wayland(backend, wayland, x11) && wayland && wayland[0]) {
        kn = snprintf(key, sizeof(key), "wl:%s", wayland);
    } else if (x11 && x11[0]) {
        kn = snprintf(key, sizeof(key), "x11:%s", x11);
    } else {
        kn = snprintf(key, sizeof(key), "default");
    }
    if (kn < 0 || (size_t)kn >= sizeof(key)) return -1;

    unsigned long long hash = (unsigned long long)mp_fnv1a(key);
    int dn = snprintf(dir_out, dir_cap, "%s/mark-preview", runtime);
    if (dn < 0 || (size_t)dn >= dir_cap) return -1;

    int sn = snprintf(sock_out, sock_cap, "%s/v1-%016llx.sock", dir_out, hash);
    if (sn < 0 || (size_t)sn >= sock_cap) return -1;

    if (lock_out && lock_cap > 0) {
        int ln = snprintf(lock_out, lock_cap, "%s/v1-%016llx.lock", dir_out, hash);
        if (ln < 0 || (size_t)ln >= lock_cap) return -1;
    }
    return 0;
}

// Verify dir exists, is not a symlink, is owned by geteuid(), and has mode 0700.
static inline int mp_verify_socket_dir(const char* dir, int create_if_missing) {
    if (create_if_missing) {
        if (mkdir(dir, 0700) != 0 && errno != EEXIST) return -1;
    }
    struct stat st;
    if (lstat(dir, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) return -1;
    if (st.st_uid != geteuid()) return -1;
    if ((st.st_mode & 0077) != 0) {
        if (!create_if_missing || chmod(dir, 0700) != 0) return -1;
    }
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif // MARK_PREVIEW_IPC_H
