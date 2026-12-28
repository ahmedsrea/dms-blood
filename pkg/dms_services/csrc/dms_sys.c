#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <pwd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <ifaddrs.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <time.h>
#include <spawn.h>
#include <sys/wait.h>
#include <signal.h>
#include <security/pam_appl.h>

extern char **environ;

/* Securely zeroize memory (immune to dead-store elimination). */
void dms_sys_zeroize(uint8_t *buf, size_t len) {
    if (buf && len > 0) explicit_bzero(buf, len);
}

/* Real UID username lookup via getpwuid_r (never falls back to literal "user" when NSS/passwd works). */
int32_t dms_sys_current_username(uint8_t *out_buf, size_t out_cap) {
    if (!out_buf || out_cap == 0) return 0;
    struct passwd pwd;
    struct passwd *res = NULL;
    char buf[4096];
    if (getpwuid_r(geteuid(), &pwd, buf, sizeof(buf), &res) == 0 && res && res->pw_name && res->pw_name[0] != '\0') {
        size_t n = strlen(res->pw_name);
        if (n > out_cap) n = out_cap;
        memcpy(out_buf, res->pw_name, n);
        return (int32_t)n;
    }
    const char *env_u = getenv("USER");
    if (env_u && env_u[0] != '\0') {
        size_t n = strlen(env_u);
        if (n > out_cap) n = out_cap;
        memcpy(out_buf, env_u, n);
        return (int32_t)n;
    }
    return 0;
}

/* Check if a path is a directory (following symlinks via stat, for XDG desktop entry subdirs). */
int32_t dms_sys_is_dir(const uint8_t *path_bytes, size_t path_len) {
    if (!path_bytes || path_len == 0 || path_len >= 4096) return 0;
    char path[4096];
    memcpy(path, path_bytes, path_len);
    path[path_len] = '\0';
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return S_ISDIR(st.st_mode) ? 1 : 0;
}

static int64_t sys_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

/* Timed non-blocking Unix socket connect returning a non-blocking fd, or -1 on timeout/error. */
int32_t dms_sys_connect_unix_timeout(const uint8_t *path_bytes, size_t path_len, int32_t timeout_ms) {
    if (!path_bytes || path_len == 0 || path_len >= sizeof(((struct sockaddr_un *)0)->sun_path)) return -1;
    char sock_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    memcpy(sock_path, path_bytes, path_len);
    sock_path[path_len] = '\0';
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, sock_path, path_len + 1);
    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc == 0) return fd;
    if (errno != EINPROGRESS && errno != EAGAIN) {
        close(fd);
        return -1;
    }
    int64_t deadline = sys_mono_ms() + (timeout_ms > 0 ? timeout_ms : 1);
    for (;;) {
        int64_t rem = deadline - sys_mono_ms();
        if (rem <= 0) {
            close(fd);
            return -1;
        }
        struct pollfd pfd = { .fd = fd, .events = POLLOUT };
        int pr = poll(&pfd, 1, (int)(rem > 250 ? 250 : rem));
        if (pr < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (pr == 0) continue;
        int so_err = 0;
        socklen_t slen = sizeof(so_err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
            close(fd);
            return -1;
        }
        return fd;
    }
}

/* Double-fork detached process launcher from NUL-delimited argv buffer (ZERO zombies, reparented to init). */
int32_t dms_sys_spawn_detached_nul(const uint8_t *buf, size_t len) {
    if (!buf || len == 0 || len > 65536) return 0;
    char *copy = (char *)malloc(len + 2);
    if (!copy) return 0;
    memcpy(copy, buf, len);
    copy[len] = '\0';
    copy[len + 1] = '\0';

    char *argv[128];
    int argc = 0;
    size_t i = 0;
    while (i < len && argc < 127) {
        if (copy[i] == '\0') { i++; continue; }
        argv[argc++] = copy + i;
        while (i < len && copy[i] != '\0') i++;
        if (i < len) i++;
    }
    argv[argc] = NULL;
    if (argc == 0) { free(copy); return 0; }

    pid_t mid = fork();
    if (mid < 0) {
        free(copy);
        return 0;
    }
    if (mid == 0) {
        setsid();
        pid_t grand = fork();
        if (grand == 0) {
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) {
                dup2(dn, STDIN_FILENO);
                dup2(dn, STDOUT_FILENO);
                dup2(dn, STDERR_FILENO);
                if (dn > 2) close(dn);
            }
            /* Close inherited FDs (Wayland, IPC, Niri, eventfds) above stderr */
            long max_fd = sysconf(_SC_OPEN_MAX);
            if (max_fd < 0 || max_fd > 4096) max_fd = 1024;
            for (int fd = 3; fd < (int)max_fd; fd++) close(fd);
            execvp(argv[0], argv);
            _exit(127);
        }
        _exit(grand > 0 ? 0 : 1);
    }
    int st = 0;
    while (waitpid(mid, &st, 0) < 0 && errno == EINTR) {}
    free(copy);
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 1 : 0;
}

/* Check if a directory exists and is writable/searchable by the current user. */
int32_t dms_sys_is_writable_dir(const uint8_t *path_bytes, size_t path_len) {
    if (!path_bytes || path_len == 0 || path_len >= 4096) return 0;
    char path[4096];
    memcpy(path, path_bytes, path_len);
    path[path_len] = '\0';
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
    return access(path, W_OK | X_OK) == 0 ? 1 : 0;
}

/* Check if a path is an executable regular file (honoring X_OK for TryExec and session discovery). */
int32_t dms_sys_is_executable_file(const uint8_t *path_bytes, size_t path_len) {
    if (!path_bytes || path_len == 0 || path_len >= 4096) return 0;
    char path[4096];
    memcpy(path, path_bytes, path_len);
    path[path_len] = '\0';
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return 0;
    return access(path, X_OK) == 0 ? 1 : 0;
}

/* Safely verify that an existing path is a Unix socket owned by geteuid() before unlinking. */
int32_t dms_sys_can_unlink_own_socket(const uint8_t *path_bytes, size_t path_len) {
    if (!path_bytes || path_len == 0 || path_len >= 4096) return 0;
    char path[4096];
    memcpy(path, path_bytes, path_len);
    path[path_len] = '\0';
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (!S_ISSOCK(st.st_mode)) return 0;
    return st.st_uid == geteuid() ? 1 : 0;
}

/* Ensure ancestor directories exist (rejecting foreign symlinks) and final directory is 0700 owned by geteuid(). */
int32_t dms_sys_ensure_private_dir(const uint8_t *path_bytes, size_t path_len) {
    if (!path_bytes || path_len == 0 || path_len >= 4096) return 0;
    char path[4096];
    memcpy(path, path_bytes, path_len);
    path[path_len] = '\0';
    uid_t me = geteuid();

    /* Walk ancestors: create missing dirs with 0700, reject foreign/non-sticky directories or symlinks to foreign dirs. */
    for (size_t i = 1; i < path_len; i++) {
        if (path[i] == '/') {
            path[i] = '\0';
            if (mkdir(path, 0700) != 0 && errno != EEXIST) {
                return 0;
            }
            struct stat ast;
            if (lstat(path, &ast) != 0) return 0;
            if (S_ISLNK(ast.st_mode)) {
                struct stat tgt;
                if (stat(path, &tgt) != 0 || !S_ISDIR(tgt.st_mode)) return 0;
                if (tgt.st_uid != me && tgt.st_uid != 0) return 0;
            } else {
                if (!S_ISDIR(ast.st_mode)) return 0;
                if (ast.st_uid != me && ast.st_uid != 0 && (ast.st_mode & S_ISVTX) == 0) return 0;
            }
            path[i] = '/';
        }
    }
    if (mkdir(path, 0700) != 0 && errno != EEXIST) return 0;
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (!S_ISDIR(st.st_mode)) return 0;
    if (st.st_uid != me) return 0;
    if ((st.st_mode & 0077) != 0) {
        if (chmod(path, 0700) != 0) return 0;
    }
    return 1;
}

/* Atomically write a private file (mode 0600, O_NOFOLLOW) inside a 0700 parent directory. */
int32_t dms_sys_write_private_file(const uint8_t *path_bytes, size_t path_len,
                                   const uint8_t *data_bytes, size_t data_len) {
    if (!path_bytes || path_len == 0 || path_len >= 4000) return 0;
    if (data_len > 0 && !data_bytes) return 0;
    char path[4096];
    memcpy(path, path_bytes, path_len);
    path[path_len] = '\0';

    char *slash = strrchr(path, '/');
    if (slash && slash > path) {
        if (!dms_sys_ensure_private_dir((const uint8_t *)path, (size_t)(slash - path))) {
            return 0;
        }
    }

    char tmp[4096];
    int tn = snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
    if (tn <= 0 || (size_t)tn >= sizeof(tmp)) return 0;

    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return 0;

    size_t off = 0;
    while (off < data_len) {
        ssize_t w = write(fd, data_bytes + off, data_len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            close(fd);
            unlink(tmp);
            return 0;
        }
        off += (size_t)w;
    }
    if (fchmod(fd, 0600) != 0) {
        close(fd);
        unlink(tmp);
        return 0;
    }
    if (close(fd) != 0) {
        unlink(tmp);
        return 0;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return 0;
    }
    return 1;
}

/* Poll a single raw fd for readability (mode=0) or writability (mode=1) with timeout_ms.
 * Returns 1 if ready, 0 on timeout, -1 on error/HUP. */
int32_t dms_sys_poll_fd(int32_t fd, int32_t timeout_ms, int32_t for_write) {
    if (fd < 0) return -1;
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = for_write ? POLLOUT : POLLIN;
    pfd.revents = 0;
    int pr;
    do {
        pr = poll(&pfd, 1, timeout_ms);
    } while (pr < 0 && errno == EINTR);
    if (pr < 0) return -1;
    if (pr == 0) return 0;
    if (pfd.revents & (POLLERR | POLLNVAL)) return -1;
    if (for_write) {
        if (pfd.revents & POLLHUP) return -1;
        return (pfd.revents & POLLOUT) ? 1 : 0;
    }
    if (pfd.revents & POLLIN) return 1;
    if (pfd.revents & POLLHUP) return -1;
    return 0;
}

static pthread_mutex_t g_pw_mu = PTHREAD_MUTEX_INITIALIZER;

/* Thread-safe enumeration of loginable human users via NSS/getpwent() into newline-separated UTF-8 buffer. */
int32_t dms_sys_list_nss_users(uint8_t *out_buf, size_t out_cap) {
    if (!out_buf || out_cap == 0) return 0;
    size_t used = 0;
    pthread_mutex_lock(&g_pw_mu);
    setpwent();
    struct passwd *pw = NULL;
    while ((pw = getpwent()) != NULL) {
        if (!pw->pw_name || !pw->pw_shell) continue;
        if (pw->pw_uid < 1000u || pw->pw_uid >= 60000u) continue;
        if (strcmp(pw->pw_name, "nobody") == 0 || strcmp(pw->pw_name, "greeter") == 0) continue;
        size_t slen = strlen(pw->pw_shell);
        if (slen >= 7 && strcmp(pw->pw_shell + slen - 7, "nologin") == 0) continue;
        if (slen >= 6 && strcmp(pw->pw_shell + slen - 6, "/false") == 0) continue;

        size_t nlen = strlen(pw->pw_name);
        if (used + nlen + 1u > out_cap) break;
        memcpy(out_buf + used, pw->pw_name, nlen);
        used += nlen;
        out_buf[used++] = '\n';
    }
    endpwent();
    pthread_mutex_unlock(&g_pw_mu);
    return (int32_t)used;
}

/* ── Real Linux PAM authentication (zeroized + async background worker for non-blocking UI) ── */

typedef struct {
    const char *password;
} PamConvCtx;

static int pam_conv_fn(int num_msg, const struct pam_message **msg, struct pam_response **resp, void *appdata) {
    if (num_msg <= 0 || num_msg > 64) return PAM_CONV_ERR;
    PamConvCtx *ctx = (PamConvCtx *)appdata;
    struct pam_response *replies = (struct pam_response *)calloc((size_t)num_msg, sizeof(struct pam_response));
    if (!replies) return PAM_BUF_ERR;

    for (int i = 0; i < num_msg; i++) {
        if (msg[i]->msg_style == PAM_PROMPT_ECHO_OFF) {
            replies[i].resp = strdup(ctx && ctx->password ? ctx->password : "");
            if (!replies[i].resp) {
                for (int j = 0; j < i; j++) {
                    if (replies[j].resp) {
                        explicit_bzero(replies[j].resp, strlen(replies[j].resp));
                        free(replies[j].resp);
                    }
                }
                free(replies);
                return PAM_BUF_ERR;
            }
        } else if (msg[i]->msg_style == PAM_PROMPT_ECHO_ON) {
            for (int j = 0; j < i; j++) {
                if (replies[j].resp) {
                    explicit_bzero(replies[j].resp, strlen(replies[j].resp));
                    free(replies[j].resp);
                }
            }
            free(replies);
            return PAM_CONV_ERR;
        }
    }
    *resp = replies;
    return PAM_SUCCESS;
}

int32_t dms_sys_pam_verify(const uint8_t *user_bytes, size_t user_len, const uint8_t *pw_bytes, size_t pw_len) {
    if (!user_bytes || user_len == 0 || user_len >= 256 || pw_len >= 1024) return 0;
    if (!pw_bytes && pw_len > 0) return 0;
    char user[256];
    char pw[1024];
    memcpy(user, user_bytes, user_len);
    user[user_len] = '\0';
    if (pw_bytes && pw_len > 0) memcpy(pw, pw_bytes, pw_len);
    pw[pw_len] = '\0';

    PamConvCtx ctx = { .password = pw };
    struct pam_conv conv = { .conv = pam_conv_fn, .appdata_ptr = &ctx };
    pam_handle_t *pamh = NULL;
    int rc = pam_start("login", user, &conv, &pamh);
    if (rc == PAM_SUCCESS) {
        rc = pam_authenticate(pamh, PAM_SILENT);
        if (rc == PAM_SUCCESS) {
            rc = pam_acct_mgmt(pamh, PAM_SILENT);
        }
    }
    if (pamh) pam_end(pamh, rc);
    explicit_bzero(pw, sizeof(pw));
    return rc == PAM_SUCCESS ? 1 : 0;
}

typedef struct {
    pthread_mutex_t mu;
    int running;
    int done;
    int ok;
    uint32_t generation;
    uint32_t cancelled_gen;
    uint32_t next_gen;
    char username[256];
    char password[1024];
} PamWorker;

static PamWorker g_pw = { .mu = PTHREAD_MUTEX_INITIALIZER, .next_gen = 1u };

static void *pam_worker_main(void *arg) {
    (void)arg;
    char user[256];
    char pw[1024];
    pthread_mutex_lock(&g_pw.mu);
    memcpy(user, g_pw.username, sizeof(user));
    memcpy(pw, g_pw.password, sizeof(pw));
    explicit_bzero(g_pw.password, sizeof(g_pw.password));
    pthread_mutex_unlock(&g_pw.mu);

    int ok = dms_sys_pam_verify((const uint8_t *)user, strlen(user), (const uint8_t *)pw, strlen(pw));
    explicit_bzero(pw, sizeof(pw));

    pthread_mutex_lock(&g_pw.mu);
    if (g_pw.cancelled_gen == g_pw.generation) {
        g_pw.done = 0;
        g_pw.ok = 0;
    } else {
        g_pw.ok = ok;
        g_pw.done = 1;
    }
    g_pw.running = 0;
    pthread_mutex_unlock(&g_pw.mu);
    return NULL;
}

/* Returns positive generation token (>0) on start, -1 busy, -2 invalid input, -3 thread spawn failure. */
int32_t dms_sys_pam_start_async(const uint8_t *user, size_t user_len, const uint8_t *pw, size_t pw_len) {
    if (!user || user_len == 0 || user_len >= sizeof(g_pw.username)) return -2;
    if (pw_len >= sizeof(g_pw.password) || (!pw && pw_len > 0)) return -2;

    pthread_mutex_lock(&g_pw.mu);
    if (g_pw.running) {
        pthread_mutex_unlock(&g_pw.mu);
        return -1;
    }
    uint32_t gen = g_pw.next_gen++;
    if (gen == 0 || gen > 0x7FFFFFFFu) { gen = 1u; g_pw.next_gen = 2u; }
    g_pw.generation = gen;
    g_pw.cancelled_gen = 0;
    memcpy(g_pw.username, user, user_len); g_pw.username[user_len] = '\0';
    if (pw && pw_len > 0) memcpy(g_pw.password, pw, pw_len);
    g_pw.password[pw_len] = '\0';
    g_pw.done = 0;
    g_pw.ok = 0;
    g_pw.running = 1;
    pthread_mutex_unlock(&g_pw.mu);

    pthread_t tid;
    if (pthread_create(&tid, NULL, pam_worker_main, NULL) != 0) {
        pthread_mutex_lock(&g_pw.mu);
        explicit_bzero(g_pw.password, sizeof(g_pw.password));
        g_pw.running = 0;
        pthread_mutex_unlock(&g_pw.mu);
        return -3;
    }
    pthread_detach(tid);
    return (int32_t)gen;
}

void dms_sys_pam_cancel_async(uint32_t gen) {
    if (gen == 0) return;
    pthread_mutex_lock(&g_pw.mu);
    if (g_pw.generation == gen) {
        g_pw.cancelled_gen = gen;
        if (g_pw.done) {
            g_pw.done = 0;
            g_pw.ok = 0;
        }
    }
    pthread_mutex_unlock(&g_pw.mu);
}

/* Returns: 0=idle/cancelled, 1=in_progress, 2=succeeded, 3=failed. */
int32_t dms_sys_pam_poll_async(uint32_t expected_gen) {
    pthread_mutex_lock(&g_pw.mu);
    if (expected_gen != 0 && g_pw.generation != expected_gen) {
        pthread_mutex_unlock(&g_pw.mu);
        return 0;
    }
    if (g_pw.cancelled_gen == g_pw.generation && g_pw.generation != 0) {
        g_pw.done = 0;
        pthread_mutex_unlock(&g_pw.mu);
        return 0;
    }
    if (g_pw.running) {
        pthread_mutex_unlock(&g_pw.mu);
        return 1;
    }
    if (!g_pw.done) {
        pthread_mutex_unlock(&g_pw.mu);
        return 0;
    }
    int ok = g_pw.ok;
    g_pw.done = 0;
    pthread_mutex_unlock(&g_pw.mu);
    return ok ? 2 : 3;
}

/* ── Non-blocking background greetd auth worker thread with atomic cancel + timed connect + strict JSON ── */

typedef struct {
    pthread_mutex_t mu;
    int running;
    _Atomic int cancel_req;
    int done;
    int ok;
    char err_msg[256];
    char sock_path[512];
    char username[256];
    char password[1024];
    char start_json[4096];
} GreetdWorker;

static GreetdWorker g_gw = { .mu = PTHREAD_MUTEX_INITIALIZER };

static int write_all_timeout(int fd, const uint8_t *buf, size_t len, int timeout_ms, _Atomic int *cancel_flag) {
    size_t sent = 0;
    int64_t deadline = sys_mono_ms() + timeout_ms;
    while (sent < len) {
        if (cancel_flag && atomic_load(cancel_flag)) return -2;
        int64_t rem = deadline - sys_mono_ms();
        if (rem <= 0) return -3;
        struct pollfd pfd = { .fd = fd, .events = POLLOUT };
        int pr = poll(&pfd, 1, (int)(rem > 150 ? 150 : rem));
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pr == 0) continue;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;
        ssize_t n = send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static int read_exact_timeout(int fd, uint8_t *buf, size_t len, int timeout_ms, _Atomic int *cancel_flag) {
    size_t got = 0;
    int64_t deadline = sys_mono_ms() + timeout_ms;
    while (got < len) {
        if (cancel_flag && atomic_load(cancel_flag)) return -2;
        int64_t rem = deadline - sys_mono_ms();
        if (rem <= 0) return -3;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, (int)(rem > 150 ? 150 : rem));
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pr == 0) continue;
        if ((pfd.revents & (POLLERR | POLLNVAL)) && !(pfd.revents & POLLIN)) return -1;
        ssize_t n = recv(fd, buf + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return -1;
        }
        if (n == 0) return -1;
        got += (size_t)n;
    }
    return 0;
}

static int connect_unix_timeout(const char *sock_path, int timeout_ms, _Atomic int *cancel_flag) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    strcpy(addr.sun_path, sock_path);
    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc == 0) return fd;
    if (errno != EINPROGRESS && errno != EAGAIN) {
        close(fd);
        return -1;
    }
    int64_t deadline = sys_mono_ms() + timeout_ms;
    for (;;) {
        if (cancel_flag && atomic_load(cancel_flag)) { close(fd); return -2; }
        int64_t rem = deadline - sys_mono_ms();
        if (rem <= 0) { close(fd); return -3; }
        struct pollfd pfd = { .fd = fd, .events = POLLOUT };
        int pr = poll(&pfd, 1, (int)(rem > 150 ? 150 : rem));
        if (pr < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (pr == 0) continue;
        int so_err = 0;
        socklen_t slen = sizeof(so_err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
            close(fd);
            return -1;
        }
        return fd;
    }
}

static int greetd_send_frame(int fd, const char *json, int timeout_ms, _Atomic int *cancel_flag) {
    uint32_t len = (uint32_t)strlen(json);
    uint8_t hdr[4] = {
        (uint8_t)(len & 0xFFu),
        (uint8_t)((len >> 8) & 0xFFu),
        (uint8_t)((len >> 16) & 0xFFu),
        (uint8_t)((len >> 24) & 0xFFu),
    };
    int rc = write_all_timeout(fd, hdr, 4, timeout_ms, cancel_flag);
    if (rc != 0) return rc;
    return write_all_timeout(fd, (const uint8_t *)json, len, timeout_ms, cancel_flag);
}

static int greetd_recv_frame(int fd, char *out, size_t out_cap, int timeout_ms, _Atomic int *cancel_flag) {
    uint8_t hdr[4];
    int rc = read_exact_timeout(fd, hdr, 4, timeout_ms, cancel_flag);
    if (rc != 0) return rc;
    uint32_t len = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) | ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
    if (len == 0 || len >= out_cap) return -1;
    rc = read_exact_timeout(fd, (uint8_t *)out, len, timeout_ms, cancel_flag);
    if (rc != 0) return rc;
    out[len] = '\0';
    return 0;
}

/* Escape UTF-8 text into a JSON string buffer. Returns 1 on full success, 0 if truncated/overflowed. */
static int json_escape_into(char *dst, size_t dst_cap, const char *src) {
    size_t w = 0;
    for (size_t i = 0; src[i] != '\0'; i++) {
        unsigned char c = (unsigned char)src[i];
        size_t need = (c == '"' || c == '\\' || c == '\n' || c == '\r' || c == '\t') ? 2u : (c < 0x20u ? 6u : 1u);
        if (w + need + 1u > dst_cap) {
            dst[0] = '\0';
            return 0;
        }
        if (c == '"' || c == '\\') {
            dst[w++] = '\\';
            dst[w++] = (char)c;
        } else if (c == '\n') { dst[w++] = '\\'; dst[w++] = 'n'; }
        else if (c == '\r') { dst[w++] = '\\'; dst[w++] = 'r'; }
        else if (c == '\t') { dst[w++] = '\\'; dst[w++] = 't'; }
        else if (c < 0x20u) {
            w += (size_t)snprintf(dst + w, dst_cap - w, "\\u%04x", (unsigned)c);
        } else {
            dst[w++] = (char)c;
        }
    }
    dst[w] = '\0';
    return 1;
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

/* Minimal strict top-level JSON string field extractor (supports \uXXXX BMP escapes). */
static int json_extract_field(const char *json, const char *key, char *out, size_t out_cap) {
    if (!json || !key || !out || out_cap == 0) return 0;
    size_t klen = strlen(key);
    int depth = 0;
    const char *p = json;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p == '{' || *p == '[') { depth++; p++; continue; }
        if (*p == '}' || *p == ']') { if (depth > 0) depth--; p++; continue; }
        if (*p == '"' && depth == 1) {
            const char *ks = ++p;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1]) p += 2; else p++;
            }
            size_t found_len = (size_t)(p - ks);
            if (*p == '"') p++;
            while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
            if (*p == ':') {
                p++;
                while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
                if (found_len == klen && memcmp(ks, key, klen) == 0 && *p == '"') {
                    p++;
                    size_t w = 0;
                    while (*p && *p != '"') {
                        if (*p == '\\' && p[1]) {
                            p++;
                            char ch = *p++;
                            if (ch == 'u' && p[0] && p[1] && p[2] && p[3]) {
                                int h0 = hex_nibble(p[0]), h1 = hex_nibble(p[1]), h2 = hex_nibble(p[2]), h3 = hex_nibble(p[3]);
                                if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
                                    uint32_t cp = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                                    p += 4;
                                    if (cp < 0x80u && w + 1 < out_cap) {
                                        out[w++] = (char)cp;
                                    } else if (cp < 0x800u && w + 2 < out_cap) {
                                        out[w++] = (char)(0xC0u | (cp >> 6));
                                        out[w++] = (char)(0x80u | (cp & 0x3Fu));
                                    } else if (w + 3 < out_cap) {
                                        out[w++] = (char)(0xE0u | (cp >> 12));
                                        out[w++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
                                        out[w++] = (char)(0x80u | (cp & 0x3Fu));
                                    }
                                    continue;
                                }
                            }
                            if (ch == 'n') ch = '\n';
                            else if (ch == 'r') ch = '\r';
                            else if (ch == 't') ch = '\t';
                            else if (ch == 'b') ch = '\b';
                            else if (ch == 'f') ch = '\f';
                            if (w + 1 < out_cap) out[w++] = ch;
                        } else {
                            if (w + 1 < out_cap) out[w++] = *p;
                            p++;
                        }
                    }
                    out[w] = '\0';
                    return 1;
                }
            }
            continue;
        }
        if (*p == '"') {
            p++;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1]) p += 2; else p++;
            }
            if (*p == '"') p++;
            continue;
        }
        p++;
    }
    return 0;
}

static void *greetd_worker_main(void *arg) {
    (void)arg;
    char sock_path[512];
    char user[256];
    char pw[1024];
    char start_json[4096];

    pthread_mutex_lock(&g_gw.mu);
    memcpy(sock_path, g_gw.sock_path, sizeof(sock_path));
    memcpy(user, g_gw.username, sizeof(user));
    memcpy(pw, g_gw.password, sizeof(pw));
    memcpy(start_json, g_gw.start_json, sizeof(start_json));
    explicit_bzero(g_gw.password, sizeof(g_gw.password));
    pthread_mutex_unlock(&g_gw.mu);

    int ok = 0;
    char err[256] = {0};
    char req[8192] = {0};
    char resp[16384] = {0};

    int fd = connect_unix_timeout(sock_path, 5000, &g_gw.cancel_req);
    if (fd < 0) {
        snprintf(err, sizeof(err), fd == -2 ? "Authentication cancelled" : (fd == -3 ? "greetd connect timed out" : "Could not connect to greetd socket"));
        goto finish;
    }

    char esc_user[1536];
    if (!json_escape_into(esc_user, sizeof(esc_user), user)) {
        snprintf(err, sizeof(err), "Username too long to encode");
        close(fd);
        goto finish;
    }
    snprintf(req, sizeof(req), "{\"type\":\"create_session\",\"username\":\"%s\"}", esc_user);

    int rc = greetd_send_frame(fd, req, 15000, &g_gw.cancel_req);
    if (rc == 0) rc = greetd_recv_frame(fd, resp, sizeof(resp), 15000, &g_gw.cancel_req);
    if (rc != 0) {
        snprintf(err, sizeof(err), rc == -2 ? "Authentication cancelled" : (rc == -3 ? "greetd timed out" : "greetd CreateSession failed"));
        close(fd);
        goto finish;
    }

    int pw_sent = 0;
    int authed = 0;
    for (int step = 0; step < 12; step++) {
        char rtype[64] = {0};
        if (!json_extract_field(resp, "type", rtype, sizeof(rtype))) {
            greetd_send_frame(fd, "{\"type\":\"cancel_session\"}", 2000, NULL);
            snprintf(err, sizeof(err), "Malformed greetd response");
            close(fd);
            goto finish;
        }
        if (strcmp(rtype, "success") == 0) {
            authed = 1;
            break;
        }
        if (strcmp(rtype, "error") == 0) {
            greetd_send_frame(fd, "{\"type\":\"cancel_session\"}", 2000, NULL);
            char etype[64] = {0};
            char edesc[192] = {0};
            json_extract_field(resp, "error_type", etype, sizeof(etype));
            json_extract_field(resp, "description", edesc, sizeof(edesc));
            if (strcmp(etype, "auth_error") == 0) {
                snprintf(err, sizeof(err), "Incorrect password");
            } else if (edesc[0] != '\0') {
                snprintf(err, sizeof(err), "%s", edesc);
            } else {
                snprintf(err, sizeof(err), "Authentication failed");
            }
            close(fd);
            goto finish;
        }
        if (strcmp(rtype, "auth_message") == 0) {
            char mtype[64] = {0};
            json_extract_field(resp, "auth_message_type", mtype, sizeof(mtype));
            if (strcmp(mtype, "secret") == 0) {
                if (pw_sent) {
                    greetd_send_frame(fd, "{\"type\":\"cancel_session\"}", 2000, NULL);
                    snprintf(err, sizeof(err), "Incorrect password");
                    close(fd);
                    goto finish;
                }
                pw_sent = 1;
                char esc_pw[6200];
                if (!json_escape_into(esc_pw, sizeof(esc_pw), pw)) {
                    explicit_bzero(esc_pw, sizeof(esc_pw));
                    greetd_send_frame(fd, "{\"type\":\"cancel_session\"}", 2000, NULL);
                    snprintf(err, sizeof(err), "Password too long to encode");
                    close(fd);
                    goto finish;
                }
                snprintf(req, sizeof(req), "{\"type\":\"post_auth_message_response\",\"response\":\"%s\"}", esc_pw);
                explicit_bzero(esc_pw, sizeof(esc_pw));
            } else if (strcmp(mtype, "visible") == 0) {
                greetd_send_frame(fd, "{\"type\":\"cancel_session\"}", 2000, NULL);
                snprintf(err, sizeof(err), "Interactive visible PAM prompt is not supported");
                close(fd);
                goto finish;
            } else {
                snprintf(req, sizeof(req), "{\"type\":\"post_auth_message_response\",\"response\":null}");
            }
            rc = greetd_send_frame(fd, req, 15000, &g_gw.cancel_req);
            explicit_bzero(req, sizeof(req));
            if (rc == 0) rc = greetd_recv_frame(fd, resp, sizeof(resp), 15000, &g_gw.cancel_req);
            if (rc != 0) {
                greetd_send_frame(fd, "{\"type\":\"cancel_session\"}", 2000, NULL);
                snprintf(err, sizeof(err), rc == -2 ? "Authentication cancelled" : (rc == -3 ? "Authentication timed out" : "greetd auth response failed"));
                close(fd);
                goto finish;
            }
            continue;
        }
        greetd_send_frame(fd, "{\"type\":\"cancel_session\"}", 2000, NULL);
        snprintf(err, sizeof(err), "Unexpected greetd response");
        close(fd);
        goto finish;
    }

    if (!authed) {
        greetd_send_frame(fd, "{\"type\":\"cancel_session\"}", 2000, NULL);
        snprintf(err, sizeof(err), "Authentication did not complete");
        close(fd);
        goto finish;
    }

    rc = greetd_send_frame(fd, start_json, 15000, &g_gw.cancel_req);
    if (rc == 0) rc = greetd_recv_frame(fd, resp, sizeof(resp), 15000, &g_gw.cancel_req);
    close(fd);
    char start_type[64] = {0};
    if (rc == -2) {
        snprintf(err, sizeof(err), "Authentication cancelled");
    } else if (rc == -3) {
        snprintf(err, sizeof(err), "Session start timed out");
    } else if (rc == 0 && json_extract_field(resp, "type", start_type, sizeof(start_type)) && strcmp(start_type, "success") == 0) {
        ok = 1;
    } else {
        snprintf(err, sizeof(err), "Failed to start desktop session");
    }

finish:
    explicit_bzero(pw, sizeof(pw));
    explicit_bzero(req, sizeof(req));
    pthread_mutex_lock(&g_gw.mu);
    g_gw.ok = ok;
    memcpy(g_gw.err_msg, err, sizeof(g_gw.err_msg));
    g_gw.done = 1;
    g_gw.running = 0;
    pthread_mutex_unlock(&g_gw.mu);
    return NULL;
}

/* Returns: 1=started, -1=busy, -2=invalid socket, -3=invalid user, -4=password too long, -5=invalid cmd, -6=spawn error. */
int32_t dms_sys_greetd_start_async(
    const uint8_t *sock, size_t sock_len,
    const uint8_t *user, size_t user_len,
    const uint8_t *pw, size_t pw_len,
    const uint8_t *start_json, size_t start_len
) {
    if (!sock || sock_len == 0 || sock_len >= sizeof(g_gw.sock_path)) return -2;
    if (!user || user_len == 0 || user_len >= sizeof(g_gw.username)) return -3;
    if (pw_len >= sizeof(g_gw.password) || (!pw && pw_len > 0)) return -4;
    if (!start_json || start_len == 0 || start_len >= sizeof(g_gw.start_json)) return -5;

    pthread_mutex_lock(&g_gw.mu);
    if (g_gw.running) {
        pthread_mutex_unlock(&g_gw.mu);
        return -1;
    }
    memcpy(g_gw.sock_path, sock, sock_len); g_gw.sock_path[sock_len] = '\0';
    memcpy(g_gw.username, user, user_len); g_gw.username[user_len] = '\0';
    if (pw && pw_len > 0) memcpy(g_gw.password, pw, pw_len);
    g_gw.password[pw_len] = '\0';
    memcpy(g_gw.start_json, start_json, start_len); g_gw.start_json[start_len] = '\0';
    atomic_store(&g_gw.cancel_req, 0);
    g_gw.done = 0;
    g_gw.ok = 0;
    g_gw.err_msg[0] = '\0';
    g_gw.running = 1;
    pthread_mutex_unlock(&g_gw.mu);

    pthread_t tid;
    if (pthread_create(&tid, NULL, greetd_worker_main, NULL) != 0) {
        pthread_mutex_lock(&g_gw.mu);
        explicit_bzero(g_gw.password, sizeof(g_gw.password));
        g_gw.running = 0;
        pthread_mutex_unlock(&g_gw.mu);
        return -6;
    }
    pthread_detach(tid);
    return 1;
}

void dms_sys_greetd_cancel_async(void) {
    atomic_store(&g_gw.cancel_req, 1);
}

int32_t dms_sys_greetd_poll_async(uint8_t *out_err, size_t out_cap) {
    pthread_mutex_lock(&g_gw.mu);
    if (g_gw.running) {
        pthread_mutex_unlock(&g_gw.mu);
        return 1;
    }
    if (!g_gw.done) {
        pthread_mutex_unlock(&g_gw.mu);
        return 0;
    }
    int ok = g_gw.ok;
    if (!ok && out_err && out_cap > 0) {
        size_t n = strlen(g_gw.err_msg);
        if (n > out_cap) n = out_cap;
        memcpy(out_err, g_gw.err_msg, n);
    }
    g_gw.done = 0;
    pthread_mutex_unlock(&g_gw.mu);
    return ok ? 2 : 3;
}

/* ── Non-blocking background system status probe worker (never stalls Wayland UI thread!) ── */

#define PROBE_OUT_CAP 16384u

typedef struct {
    pthread_mutex_t mu;
    int running;
    int done;
    int evfd;
    char out_wpctl_sink[256];
    char out_wpctl_src[256];
    char out_media_status[64];
    char out_media_title[256];
    char out_wifi_radio[64];
    char out_nm_active[512];
    char out_nm_wifi[PROBE_OUT_CAP];
    int out_wifi_scanned;
    int want_wifi_scan;
    int want_clipboard;
    int pending_rerun;
    int pending_wifi_scan;
    int pending_clipboard;
    char out_clipboard[1024];
    char out_net_ipv4[64];
    char out_net_ping[64];
} ProbeWorker;

static ProbeWorker g_probe = { .mu = PTHREAD_MUTEX_INITIALIZER, .evfd = -1 };

static void probe_signal_ui(void) {
    if (g_probe.evfd >= 0) {
        uint64_t one = 1;
        ssize_t r = write(g_probe.evfd, &one, sizeof(one));
        (void)r;
    }
}

/* Build a child envp with LC_ALL=C forced so nmcli/wpctl/playerctl never emit localized strings. */
static char **build_c_locale_envp(void) {
    size_t count = 0;
    if (environ) {
        while (environ[count]) count++;
    }
    char **envp = (char **)malloc((count + 2u) * sizeof(char *));
    if (!envp) return environ;
    size_t j = 0;
    for (size_t i = 0; i < count; i++) {
        if (strncmp(environ[i], "LC_ALL=", 7) == 0 || strncmp(environ[i], "LANG=", 5) == 0) {
            continue;
        }
        envp[j++] = environ[i];
    }
    envp[j++] = (char *)"LC_ALL=C";
    envp[j] = NULL;
    return envp;
}

static int run_cmd_capture_sync(const char *const argv[], char *out, size_t out_cap, int timeout_ms) {
    if (!out || out_cap == 0) return 0;
    out[0] = '\0';
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) != 0) return 0;
    int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, pipefd[1], STDOUT_FILENO);
    if (devnull >= 0) {
        posix_spawn_file_actions_adddup2(&fa, devnull, STDIN_FILENO);
        posix_spawn_file_actions_adddup2(&fa, devnull, STDERR_FILENO);
    }
    posix_spawn_file_actions_addclose(&fa, pipefd[0]);
    posix_spawn_file_actions_addclose(&fa, pipefd[1]);
    if (devnull >= 0) posix_spawn_file_actions_addclose(&fa, devnull);

    char **envp = build_c_locale_envp();
    pid_t pid = -1;
    int sp = posix_spawnp(&pid, argv[0], &fa, NULL, (char *const *)argv, envp);
    if (envp != environ) free(envp);
    posix_spawn_file_actions_destroy(&fa);
    close(pipefd[1]);
    if (devnull >= 0) close(devnull);
    if (sp != 0 || pid <= 0) {
        close(pipefd[0]);
        return 0;
    }

    int flags = fcntl(pipefd[0], F_GETFL, 0);
    if (flags >= 0) fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);

    size_t used = 0;
    int64_t deadline = sys_mono_ms() + timeout_ms;
    while (used + 1u < out_cap) {
        int64_t rem = deadline - sys_mono_ms();
        if (rem <= 0) break;
        struct pollfd pfd = { .fd = pipefd[0], .events = POLLIN };
        int pr = poll(&pfd, 1, (int)(rem > 100 ? 100 : rem));
        if (pr <= 0) continue;
        ssize_t n = read(pipefd[0], out + used, out_cap - 1u - used);
        if (n > 0) used += (size_t)n;
        else if (n == 0) break;
        else if (errno != EAGAIN && errno != EINTR) break;
    }
    out[used] = '\0';
    close(pipefd[0]);

    /* Wait briefly for fast-exiting child after EOF before sending SIGKILL! */
    int status = 0;
    int exited = 0;
    for (int wait_i = 0; wait_i < 25; wait_i++) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) { exited = 1; break; }
        if (w < 0) break;
        if (sys_mono_ms() >= deadline) break;
        struct timespec ts = { 0, 2000000L }; /* 2ms */
        nanosleep(&ts, NULL);
    }
    if (!exited) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        return 0;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static uint64_t clip_fnv1a(const uint8_t *buf, size_t n, uint64_t seed) {
    uint64_t h = seed;
    for (size_t i = 0; i < n; i++) {
        h ^= (uint64_t)buf[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static int run_cmd_to_file_sync(const char *const argv[], const char *out_path, int timeout_ms) {
    int outfd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (outfd < 0) return 0;
    int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, outfd, STDOUT_FILENO);
    if (devnull >= 0) {
        posix_spawn_file_actions_adddup2(&fa, devnull, STDIN_FILENO);
        posix_spawn_file_actions_adddup2(&fa, devnull, STDERR_FILENO);
    }
    posix_spawn_file_actions_addclose(&fa, outfd);
    if (devnull >= 0) posix_spawn_file_actions_addclose(&fa, devnull);
    pid_t pid = -1;
    int sp = posix_spawnp(&pid, argv[0], &fa, NULL, (char *const *)argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(outfd);
    if (devnull >= 0) close(devnull);
    if (sp != 0 || pid <= 0) {
        unlink(out_path);
        return 0;
    }
    int elapsed = 0;
    int status = 0;
    while (elapsed < timeout_ms) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 1 : 0;
        }
        if (r < 0) break;
        usleep(10000);
        elapsed += 10;
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    unlink(out_path);
    return 0;
}

static void capture_clipboard_entry(char *out, size_t out_cap) {
    if (!out || out_cap < 16) return;
    out[0] = '\0';
    static const char *const a_types[] = { "wl-paste", "--list-types", NULL };
    char types[512] = {0};
    if (!run_cmd_capture_sync(a_types, types, sizeof(types), 250)) {
        return;
    }
    if (strstr(types, "image/png") != NULL) {
        const char *xdg = getenv("XDG_CACHE_HOME");
        const char *home = getenv("HOME");
        char parent[512], dir[512], tmp[600], final_p[600];
        if (xdg && xdg[0]) {
            snprintf(parent, sizeof(parent), "%s/dms-blood", xdg);
            snprintf(dir, sizeof(dir), "%s/dms-blood/clipboard", xdg);
        } else if (home && home[0]) {
            snprintf(parent, sizeof(parent), "%s/.cache/dms-blood", home);
            snprintf(dir, sizeof(dir), "%s/.cache/dms-blood/clipboard", home);
        } else {
            return;
        }
        mkdir(parent, 0700);
        mkdir(dir, 0700);
        struct stat dst;
        if (lstat(dir, &dst) != 0 || !S_ISDIR(dst.st_mode) || dst.st_uid != geteuid()) {
            return;
        }
        chmod(dir, 0700);
        snprintf(tmp, sizeof(tmp), "%s/clip_tmp_XXXXXX", dir);
        int tfd = mkstemp(tmp);
        if (tfd < 0) return;
        close(tfd);
        static const char *const a_png[] = { "wl-paste", "--type", "image/png", NULL };
        if (run_cmd_to_file_sync(a_png, tmp, 900)) {
            struct stat st;
            if (lstat(tmp, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 64) {
                /* Full-file streaming FNV-1a hash (zero head/tail collisions, constant 8 KiB stack!) */
                uint64_t h = 14695981039346656037ULL ^ (uint64_t)st.st_size;
                FILE *fp = fopen(tmp, "rb");
                if (fp) {
                    uint8_t chunk[8192];
                    size_t got;
                    while ((got = fread(chunk, 1, sizeof(chunk), fp)) > 0) {
                        h = clip_fnv1a(chunk, got, h);
                    }
                    fclose(fp);
                }
                snprintf(final_p, sizeof(final_p), "%s/clip_%016llx.png", dir, (unsigned long long)h);
                if (rename(tmp, final_p) == 0) {
                    snprintf(out, out_cap, "[IMG]%s", final_p);
                    return;
                }
            }
            unlink(tmp);
        }
        return;
    }
    static const char *const a_clip[] = { "wl-paste", "--no-newline", NULL };
    run_cmd_capture_sync(a_clip, out, out_cap, 350);
}

int32_t dms_sys_copy_image_file(const uint8_t *path_bytes, size_t path_len) {
    if (!path_bytes || path_len == 0 || path_len >= 512) return 0;
    char path[512];
    memcpy(path, path_bytes, path_len);
    path[path_len] = '\0';
    int infd = open(path, O_RDONLY | O_CLOEXEC);
    if (infd < 0) return 0;

    pid_t pid = fork();
    if (pid < 0) {
        close(infd);
        return 0;
    }
    if (pid == 0) {
        setsid();
        pid_t pid2 = fork();
        if (pid2 == 0) {
            dup2(infd, STDIN_FILENO);
            if (infd != STDIN_FILENO) close(infd);
            int dn = open("/dev/null", O_WRONLY);
            if (dn >= 0) {
                dup2(dn, STDOUT_FILENO);
                dup2(dn, STDERR_FILENO);
                if (dn > STDERR_FILENO) close(dn);
            }
            long max_fd = sysconf(_SC_OPEN_MAX);
            if (max_fd < 0 || max_fd > 4096) max_fd = 4096;
            for (int fd = 3; fd < (int)max_fd; fd++) close(fd);
            char *const argv[] = { "wl-copy", "--type", "image/png", NULL };
            execvp("wl-copy", argv);
            _exit(127);
        }
        _exit(0);
    }
    close(infd);
    int st = 0;
    waitpid(pid, &st, 0);
    return 1;
}

static void read_active_ipv4(char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    struct ifaddrs *ifaddr = NULL;
    if (getifaddrs(&ifaddr) != 0 || !ifaddr) return;
    char fallback[64] = {0};
    for (struct ifaddrs *ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if ((ifa->ifa_flags & (IFF_UP | IFF_RUNNING)) != (IFF_UP | IFF_RUNNING) || (ifa->ifa_flags & IFF_LOOPBACK)) continue;
        const char *name = ifa->ifa_name ? ifa->ifa_name : "";
        if (!name[0] || strncmp(name, "docker", 6) == 0 || strncmp(name, "veth", 4) == 0 || strncmp(name, "br-", 3) == 0) {
            continue;
        }
        char buf[INET_ADDRSTRLEN] = {0};
        struct sockaddr_in *sin = (struct sockaddr_in *)ifa->ifa_addr;
        if (!inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) continue;
        if (strncmp(name, "wl", 2) == 0 || strncmp(name, "en", 2) == 0 || strncmp(name, "eth", 3) == 0) {
            snprintf(out, cap, "%s", buf);
            break;
        }
        if (!fallback[0]) snprintf(fallback, sizeof(fallback), "%s", buf);
    }
    if (!out[0] && fallback[0]) snprintf(out, cap, "%s", fallback);
    freeifaddrs(ifaddr);
}

static int parse_c_decimal_rounded(const char *p) {
    if (!p) return -1;
    while (*p == ' ' || *p == '\t') p++;
    if (*p < '0' || *p > '9') return -1;
    int whole = 0;
    while (*p >= '0' && *p <= '9') {
        if (whole < 1000000) whole = whole * 10 + (*p - '0');
        p++;
    }
    if (*p == '.' && p[1] >= '5' && p[1] <= '9') whole += 1;
    return whole;
}

static void probe_ping_stats(char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    char pbuf[1024] = {0};
    static const char *const a_ping[] = { "ping", "-n", "-c", "1", "-W", "1", "1.1.1.1", NULL };
    (void)run_cmd_capture_sync(a_ping, pbuf, sizeof(pbuf), 1250);
    if (!pbuf[0]) return;
    int loss = -1;
    int avg_ms = -1;
    const char *pl = strstr(pbuf, "% packet loss");
    if (pl) {
        const char *p = pl;
        while (p > pbuf && (p[-1] == '.' || (p[-1] >= '0' && p[-1] <= '9'))) p--;
        loss = parse_c_decimal_rounded(p);
    }
    const char *rtt = strstr(pbuf, "rtt min/avg/max");
    if (!rtt) rtt = strstr(pbuf, "round-trip min/avg/max");
    if (rtt) {
        const char *eq = strchr(rtt, '=');
        if (eq) {
            const char *s1 = strchr(eq + 1, '/');
            if (s1) {
                avg_ms = parse_c_decimal_rounded(s1 + 1);
            }
        }
    }
    if (avg_ms >= 0 && loss >= 0) {
        snprintf(out, cap, "%d:%d", avg_ms, loss);
    } else if (loss >= 0) {
        snprintf(out, cap, ":%d", loss);
    } else if (avg_ms >= 0) {
        snprintf(out, cap, "%d:", avg_ms);
    }
}

static void *probe_worker_main(void *arg) {
    (void)arg;
    /* Run background status probes at lower priority so UI & app launching stay instant under 100% CPU load! */
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);

    for (;;) {
        int want_scan = 0;
        int want_clip = 0;
        pthread_mutex_lock(&g_probe.mu);
        want_scan = g_probe.want_wifi_scan;
        want_clip = g_probe.want_clipboard;
        g_probe.want_wifi_scan = 0;
        g_probe.want_clipboard = 0;
        pthread_mutex_unlock(&g_probe.mu);

        char sink[256] = {0}, src[256] = {0}, mstat[64] = {0}, mtitle[256] = {0};
        char wradio[64] = {0}, nm_act[512] = {0}, clip[1024] = {0};
        char net_ipv4[64] = {0}, net_ping[64] = {0};
        char *nm_wifi = NULL;

        static const char *const a_sink[] = { "wpctl", "get-volume", "@DEFAULT_AUDIO_SINK@", NULL };
        static const char *const a_src[] = { "wpctl", "get-volume", "@DEFAULT_AUDIO_SOURCE@", NULL };
        static const char *const a_mstat[] = { "playerctl", "status", NULL };
        static const char *const a_mtitle[] = { "playerctl", "metadata", "--format", "{{ title }}", NULL };
        static const char *const a_wrad[] = { "nmcli", "radio", "wifi", NULL };
        static const char *const a_nact[] = { "nmcli", "-t", "-f", "TYPE,NAME,DEVICE", "connection", "show", "--active", NULL };

        run_cmd_capture_sync(a_sink, sink, sizeof(sink), 600);
        run_cmd_capture_sync(a_src, src, sizeof(src), 600);
        if (run_cmd_capture_sync(a_mstat, mstat, sizeof(mstat), 400)) {
            run_cmd_capture_sync(a_mtitle, mtitle, sizeof(mtitle), 400);
        }
        run_cmd_capture_sync(a_wrad, wradio, sizeof(wradio), 500);
        run_cmd_capture_sync(a_nact, nm_act, sizeof(nm_act), 600);
        read_active_ipv4(net_ipv4, sizeof(net_ipv4));
        if (want_clip) {
            capture_clipboard_entry(clip, sizeof(clip));
        }
        if (want_scan) {
            nm_wifi = (char *)calloc(1, PROBE_OUT_CAP);
            if (nm_wifi) {
                static const char *const a_wifi[] = {
                    "nmcli", "-t", "-f", "IN-USE,SSID,SIGNAL,SECURITY", "dev", "wifi", "list", "--rescan", "auto", NULL
                };
                run_cmd_capture_sync(a_wifi, nm_wifi, PROBE_OUT_CAP, 3500);
            }
            if (net_ipv4[0] != '\0') probe_ping_stats(net_ping, sizeof(net_ping));
        }

        int rerun = 0;
        pthread_mutex_lock(&g_probe.mu);
        memcpy(g_probe.out_wpctl_sink, sink, sizeof(g_probe.out_wpctl_sink));
        memcpy(g_probe.out_wpctl_src, src, sizeof(g_probe.out_wpctl_src));
        memcpy(g_probe.out_media_status, mstat, sizeof(g_probe.out_media_status));
        memcpy(g_probe.out_media_title, mtitle, sizeof(g_probe.out_media_title));
        memcpy(g_probe.out_wifi_radio, wradio, sizeof(g_probe.out_wifi_radio));
        memcpy(g_probe.out_nm_active, nm_act, sizeof(g_probe.out_nm_active));
        memcpy(g_probe.out_net_ipv4, net_ipv4, sizeof(g_probe.out_net_ipv4));
        if (want_clip) memcpy(g_probe.out_clipboard, clip, sizeof(g_probe.out_clipboard));
        if (want_scan) {
            if (nm_wifi) {
                memcpy(g_probe.out_nm_wifi, nm_wifi, PROBE_OUT_CAP);
                free(nm_wifi);
            } else {
                g_probe.out_nm_wifi[0] = '\0';
            }
            memcpy(g_probe.out_net_ping, net_ping, sizeof(g_probe.out_net_ping));
            g_probe.out_wifi_scanned = 1;
        }
        if (g_probe.pending_rerun) {
            g_probe.want_wifi_scan = g_probe.pending_wifi_scan;
            g_probe.want_clipboard = g_probe.pending_clipboard;
            g_probe.pending_rerun = 0;
            g_probe.pending_wifi_scan = 0;
            g_probe.pending_clipboard = 0;
            rerun = 1;
        } else {
            g_probe.done = 1;
            g_probe.running = 0;
        }
        pthread_mutex_unlock(&g_probe.mu);
        if (!rerun) {
            probe_signal_ui();
            break;
        }
    }
    return NULL;
}

int32_t dms_sys_probe_eventfd(void) {
    pthread_mutex_lock(&g_probe.mu);
    if (g_probe.evfd < 0) {
        g_probe.evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    }
    int fd = g_probe.evfd;
    pthread_mutex_unlock(&g_probe.mu);
    return fd;
}

void dms_sys_probe_drain_eventfd(void) {
    if (g_probe.evfd >= 0) {
        uint64_t val = 0;
        ssize_t r = read(g_probe.evfd, &val, sizeof(val));
        (void)r;
    }
}

int32_t dms_sys_probe_start(int32_t want_wifi_scan, int32_t want_clipboard) {
    pthread_mutex_lock(&g_probe.mu);
    if (g_probe.evfd < 0) {
        g_probe.evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    }
    if (g_probe.running) {
        /* Coalesce pending scan/clipboard requests instead of dropping them! */
        g_probe.pending_rerun = 1;
        if (want_wifi_scan) g_probe.pending_wifi_scan = 1;
        if (want_clipboard) g_probe.pending_clipboard = 1;
        pthread_mutex_unlock(&g_probe.mu);
        return 1;
    }
    g_probe.want_wifi_scan = want_wifi_scan ? 1 : 0;
    g_probe.want_clipboard = want_clipboard ? 1 : 0;
    g_probe.done = 0;
    g_probe.out_nm_wifi[0] = '\0';
    g_probe.out_wifi_scanned = 0;
    g_probe.running = 1;
    pthread_mutex_unlock(&g_probe.mu);

    pthread_t tid;
    if (pthread_create(&tid, NULL, probe_worker_main, NULL) != 0) {
        pthread_mutex_lock(&g_probe.mu);
        g_probe.running = 0;
        pthread_mutex_unlock(&g_probe.mu);
        return 0;
    }
    pthread_detach(tid);
    return 1;
}

/* Async Wi-Fi connect worker: runs nmcli off the UI thread, observes its real exit status,
 * and signals the main loop through the existing probe eventfd. */
typedef struct {
    pthread_mutex_t mu;
    int running;
    int done;
    int ok;
} WifiConnectState;

static WifiConnectState g_wfc = { .mu = PTHREAD_MUTEX_INITIALIZER };

typedef struct {
    char ssid[256];
    uint8_t *pw;
    size_t pw_len;
} WifiConnectReq;

static void *wifi_connect_worker_main(void *arg) {
    WifiConnectReq *r = (WifiConnectReq *)arg;
    int ok = 0;
    int pipefd[2] = { -1, -1 };
    int devnull = -1;
    posix_spawn_file_actions_t fa;
    int fa_inited = 0;
    pid_t pid = -1;

    if (!r) goto finish;

    if (r->pw && r->pw_len > 0) {
        if (pipe2(pipefd, O_CLOEXEC) != 0) goto finish;
        size_t sent = 0;
        while (sent < r->pw_len) {
            ssize_t w = write(pipefd[1], r->pw + sent, r->pw_len - sent);
            if (w <= 0) {
                if (w < 0 && errno == EINTR) continue;
                break;
            }
            sent += (size_t)w;
        }
        if (sent != r->pw_len || write(pipefd[1], "\n", 1) != 1) goto finish;
        close(pipefd[1]);
        pipefd[1] = -1;
    }

    posix_spawn_file_actions_init(&fa);
    fa_inited = 1;
    devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (devnull >= 0) {
        if (pipefd[0] >= 0) {
            posix_spawn_file_actions_adddup2(&fa, pipefd[0], STDIN_FILENO);
            if (pipefd[0] != STDIN_FILENO) posix_spawn_file_actions_addclose(&fa, pipefd[0]);
        } else if (devnull != STDIN_FILENO) {
            posix_spawn_file_actions_adddup2(&fa, devnull, STDIN_FILENO);
        }
        if (devnull != STDOUT_FILENO) posix_spawn_file_actions_adddup2(&fa, devnull, STDOUT_FILENO);
        if (devnull != STDERR_FILENO) posix_spawn_file_actions_adddup2(&fa, devnull, STDERR_FILENO);
        if (devnull != STDIN_FILENO && devnull != STDOUT_FILENO && devnull != STDERR_FILENO) {
            posix_spawn_file_actions_addclose(&fa, devnull);
        }
    } else if (pipefd[0] >= 0) {
        posix_spawn_file_actions_adddup2(&fa, pipefd[0], STDIN_FILENO);
        if (pipefd[0] != STDIN_FILENO) posix_spawn_file_actions_addclose(&fa, pipefd[0]);
    }
    char **envp = build_c_locale_envp();
    int sp = -1;
    if (r->pw && r->pw_len > 0) {
        char *const argv[] = { "nmcli", "--ask", "dev", "wifi", "connect", r->ssid, NULL };
        sp = posix_spawnp(&pid, argv[0], &fa, NULL, argv, envp);
    } else {
        char *const argv[] = { "nmcli", "dev", "wifi", "connect", r->ssid, NULL };
        sp = posix_spawnp(&pid, argv[0], &fa, NULL, argv, envp);
    }
    if (envp != environ) free(envp);
    if (pipefd[0] >= 0) { close(pipefd[0]); pipefd[0] = -1; }
    if (devnull >= 0) { close(devnull); devnull = -1; }
    if (sp != 0 || pid <= 0) goto finish;

    int status = 0;
    int exited = 0;
    int64_t deadline = sys_mono_ms() + 30000;
    while (sys_mono_ms() < deadline) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) { exited = 1; break; }
        if (w < 0) break;
        struct timespec ts = { 0, 20000000L }; /* 20ms */
        nanosleep(&ts, NULL);
    }
    if (!exited) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        ok = 0;
    } else {
        ok = (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 1 : 0;
    }

finish:
    if (fa_inited) posix_spawn_file_actions_destroy(&fa);
    if (pipefd[0] >= 0) close(pipefd[0]);
    if (pipefd[1] >= 0) close(pipefd[1]);
    if (devnull >= 0) close(devnull);
    if (r) {
        if (r->pw) {
            explicit_bzero(r->pw, r->pw_len);
            free(r->pw);
        }
        explicit_bzero(r, sizeof(*r));
        free(r);
    }
    pthread_mutex_lock(&g_wfc.mu);
    g_wfc.ok = ok;
    g_wfc.done = 1;
    g_wfc.running = 0;
    pthread_mutex_unlock(&g_wfc.mu);
    probe_signal_ui();
    return NULL;
}

/* Start Wi-Fi connect asynchronously via nmcli --ask (password sent over a private pipe,
 * never visible in /proc/<pid>/cmdline). Returns 1 if worker started, 0 on busy/spawn failure. */
int32_t dms_sys_nmcli_wifi_connect(const uint8_t *ssid, size_t ssid_len, const uint8_t *pw, size_t pw_len) {
    /* 1024 bytes + newline fits well under Linux's minimum 4 KiB pipe capacity, so the
     * pre-spawn write below can never block waiting for a reader. Wi-Fi passphrases are <= 63 chars. */
    if (!ssid || ssid_len == 0 || ssid_len >= 256 || pw_len > 1024u) return 0;

    WifiConnectReq *req = (WifiConnectReq *)calloc(1, sizeof(WifiConnectReq));
    if (!req) return 0;
    memcpy(req->ssid, ssid, ssid_len);
    req->ssid[ssid_len] = '\0';
    if (pw && pw_len > 0) {
        req->pw = (uint8_t *)malloc(pw_len);
        if (!req->pw) { free(req); return 0; }
        memcpy(req->pw, pw, pw_len);
        req->pw_len = pw_len;
    }

    pthread_mutex_lock(&g_wfc.mu);
    if (g_wfc.running) {
        pthread_mutex_unlock(&g_wfc.mu);
        if (req->pw) { explicit_bzero(req->pw, req->pw_len); free(req->pw); }
        explicit_bzero(req, sizeof(*req));
        free(req);
        return 0;
    }
    g_wfc.running = 1;
    g_wfc.done = 0;
    g_wfc.ok = 0;
    pthread_mutex_unlock(&g_wfc.mu);

    pthread_t tid;
    if (pthread_create(&tid, NULL, wifi_connect_worker_main, req) != 0) {
        pthread_mutex_lock(&g_wfc.mu);
        g_wfc.running = 0;
        pthread_mutex_unlock(&g_wfc.mu);
        if (req->pw) { explicit_bzero(req->pw, req->pw_len); free(req->pw); }
        explicit_bzero(req, sizeof(*req));
        free(req);
        return 0;
    }
    pthread_detach(tid);
    return 1;
}

/* Returns 0=idle, 1=connecting, 2=connected/ok, 3=failed (clears done when reporting result). */
int32_t dms_sys_wifi_connect_poll(void) {
    pthread_mutex_lock(&g_wfc.mu);
    int r = 0;
    if (g_wfc.running) {
        r = 1;
    } else if (g_wfc.done) {
        r = g_wfc.ok ? 2 : 3;
        g_wfc.done = 0;
    }
    pthread_mutex_unlock(&g_wfc.mu);
    return r;
}

int32_t dms_sys_probe_wifi_scanned(void) {
    pthread_mutex_lock(&g_probe.mu);
    int v = g_probe.out_wifi_scanned;
    pthread_mutex_unlock(&g_probe.mu);
    return v;
}

/* Returns 0=idle, 1=running, 2=ready. */
int32_t dms_sys_probe_poll(void) {
    pthread_mutex_lock(&g_probe.mu);
    int r = g_probe.running ? 1 : (g_probe.done ? 2 : 0);
    pthread_mutex_unlock(&g_probe.mu);
    return r;
}

/* Returns current byte length of probe field (0 when empty -> avoids allocating huge buffers!). */
int32_t dms_sys_probe_field_len(int32_t field) {
    pthread_mutex_lock(&g_probe.mu);
    const char *src = NULL;
    switch (field) {
        case 0: src = g_probe.out_wpctl_sink; break;
        case 1: src = g_probe.out_wpctl_src; break;
        case 2: src = g_probe.out_media_status; break;
        case 3: src = g_probe.out_media_title; break;
        case 4: src = g_probe.out_wifi_radio; break;
        case 5: src = g_probe.out_nm_active; break;
        case 6: src = g_probe.out_nm_wifi; break;
        case 7: src = g_probe.out_clipboard; break;
        case 8: src = g_probe.out_net_ipv4; break;
        case 9: src = g_probe.out_net_ping; break;
        default: break;
    }
    int32_t n = src ? (int32_t)strlen(src) : 0;
    pthread_mutex_unlock(&g_probe.mu);
    return n;
}

/* field: 0=sink, 1=src, 2=media_status, 3=media_title, 4=wifi_radio, 5=nm_active, 6=nm_wifi, 7=clipboard. */
int32_t dms_sys_probe_read(int32_t field, uint8_t *out, size_t cap) {
    if (!out || cap == 0) return 0;
    pthread_mutex_lock(&g_probe.mu);
    const char *src = NULL;
    switch (field) {
        case 0: src = g_probe.out_wpctl_sink; break;
        case 1: src = g_probe.out_wpctl_src; break;
        case 2: src = g_probe.out_media_status; break;
        case 3: src = g_probe.out_media_title; break;
        case 4: src = g_probe.out_wifi_radio; break;
        case 5: src = g_probe.out_nm_active; break;
        case 6: src = g_probe.out_nm_wifi; break;
        case 7: src = g_probe.out_clipboard; break;
        case 8: src = g_probe.out_net_ipv4; break;
        case 9: src = g_probe.out_net_ping; break;
        default: break;
    }
    int32_t n = 0;
    if (src) {
        size_t slen = strlen(src);
        if (slen > cap) slen = cap;
        memcpy(out, src, slen);
        n = (int32_t)slen;
    }
    pthread_mutex_unlock(&g_probe.mu);
    return n;
}

void dms_sys_probe_consume(void) {
    pthread_mutex_lock(&g_probe.mu);
    g_probe.done = 0;
    g_probe.out_wifi_scanned = 0;
    pthread_mutex_unlock(&g_probe.mu);
}
