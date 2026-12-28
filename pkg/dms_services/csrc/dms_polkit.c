#define _GNU_SOURCE
#define POLKIT_AGENT_I_KNOW_API_IS_SUBJECT_TO_CHANGE 1
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <pwd.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <polkit/polkit.h>
#include <polkitagent/polkitagent.h>

/* State codes returned by dms_polkit_state():
 * 0 = idle (no active polkit request)
 * 1 = prompt ready (UI should show dialog & wait for password)
 * 2 = verifying (password submitted to polkit-agent-helper-1)
 * 3 = succeeded (close dialog)
 * 4 = cancelled / dismissed (close dialog)
 */
typedef struct {
    pthread_mutex_t mu;
    int started;
    int stop_requested;
    int evfd;
    pthread_t thread;
    GMainContext *ctx;
    GMainLoop *loop;
    gpointer reg_handle;

    /* Current active authentication transaction (owned by GLib thread) */
    GTask *task;
    PolkitAgentSession *session;
    PolkitIdentity *identity;
    GCancellable *cancellable;
    gulong cancel_id;
    char *cookie;
    int retries;

    /* Shared UI state (protected by mu) */
    int state;
    uint32_t seq;
    uint32_t tx_id;
    int echo_on;
    char action_id[256];
    char message[512];
    char username[128];
    char prompt[256];
    char error_msg[256];
} DmsPolkitState;

static DmsPolkitState g_pk = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .evfd = -1,
};

static void pk_signal_ui(void) {
    if (g_pk.evfd >= 0) {
        uint64_t one = 1;
        ssize_t r = write(g_pk.evfd, &one, sizeof(one));
        (void)r;
    }
}

static void pk_copy_str(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* ── Custom PolkitAgentListener subclass ── */
#define DMS_TYPE_POLKIT_LISTENER (dms_polkit_listener_get_type())
G_DECLARE_FINAL_TYPE(DmsPolkitListener, dms_polkit_listener, DMS, POLKIT_LISTENER, PolkitAgentListener)

struct _DmsPolkitListener {
    PolkitAgentListener parent_instance;
};

G_DEFINE_TYPE(DmsPolkitListener, dms_polkit_listener, POLKIT_AGENT_TYPE_LISTENER)

static void pk_cleanup_session_only(void) {
    if (g_pk.session) {
        g_signal_handlers_disconnect_by_data(g_pk.session, NULL);
        g_object_unref(g_pk.session);
        g_pk.session = NULL;
    }
}

static void pk_cleanup_tx(void) {
    pk_cleanup_session_only();
    if (g_pk.cancellable && g_pk.cancel_id) {
        g_cancellable_disconnect(g_pk.cancellable, g_pk.cancel_id);
        g_pk.cancel_id = 0;
    }
    if (g_pk.cancellable) { g_object_unref(g_pk.cancellable); g_pk.cancellable = NULL; }
    if (g_pk.identity) { g_object_unref(g_pk.identity); g_pk.identity = NULL; }
    if (g_pk.cookie) {
        explicit_bzero(g_pk.cookie, strlen(g_pk.cookie));
        g_free(g_pk.cookie);
        g_pk.cookie = NULL;
    }
    if (g_pk.task) { g_object_unref(g_pk.task); g_pk.task = NULL; }
    g_pk.retries = 0;
}

static void pk_start_session(void);

static gboolean pk_restart_session_idle(gpointer data) {
    uint32_t expected_tx = (uint32_t)(uintptr_t)data;
    pthread_mutex_lock(&g_pk.mu);
    uint32_t cur_tx = g_pk.tx_id;
    pthread_mutex_unlock(&g_pk.mu);
    if (cur_tx == expected_tx && g_pk.task && g_pk.identity && g_pk.cookie) {
        pk_start_session();
    }
    return G_SOURCE_REMOVE;
}

static void on_session_request(PolkitAgentSession *session, gchar *request, gboolean echo_on, gpointer user_data) {
    (void)session; (void)user_data;
    pthread_mutex_lock(&g_pk.mu);
    g_pk.state = 1;
    g_pk.echo_on = echo_on ? 1 : 0;
    pk_copy_str(g_pk.prompt, sizeof(g_pk.prompt), request ? request : "Password:");
    g_pk.seq++;
    pthread_mutex_unlock(&g_pk.mu);
    pk_signal_ui();
}

static void on_session_show_error(PolkitAgentSession *session, gchar *text, gpointer user_data) {
    (void)session; (void)user_data;
    pthread_mutex_lock(&g_pk.mu);
    pk_copy_str(g_pk.error_msg, sizeof(g_pk.error_msg), text ? text : "Authentication failed");
    g_pk.seq++;
    pthread_mutex_unlock(&g_pk.mu);
    pk_signal_ui();
}

static void on_session_show_info(PolkitAgentSession *session, gchar *text, gpointer user_data) {
    (void)session; (void)user_data;
    pthread_mutex_lock(&g_pk.mu);
    if (text && text[0]) pk_copy_str(g_pk.prompt, sizeof(g_pk.prompt), text);
    g_pk.seq++;
    pthread_mutex_unlock(&g_pk.mu);
    pk_signal_ui();
}

static void on_session_completed(PolkitAgentSession *session, gboolean gained_authorization, gpointer user_data) {
    (void)session; (void)user_data;
    if (!g_pk.task) return;

    if (gained_authorization) {
        GTask *t = g_pk.task;
        g_pk.task = NULL;
        pk_cleanup_tx();
        pthread_mutex_lock(&g_pk.mu);
        g_pk.state = 3;
        g_pk.error_msg[0] = '\0';
        g_pk.seq++;
        pthread_mutex_unlock(&g_pk.mu);
        g_task_return_boolean(t, TRUE);
        g_object_unref(t);
        pk_signal_ui();
        return;
    }

    int cancelled = (g_pk.cancellable && g_cancellable_is_cancelled(g_pk.cancellable));
    if (!cancelled && g_pk.retries < 3 && g_pk.identity && g_pk.cookie) {
        g_pk.retries++;
        pthread_mutex_lock(&g_pk.mu);
        if (g_pk.error_msg[0] == '\0') {
            pk_copy_str(g_pk.error_msg, sizeof(g_pk.error_msg), "Authentication failed. Please try again.");
        }
        /* Keep state=2 until the restarted session emits `request` so rapid retries never hit a dead session. */
        g_pk.seq++;
        uint32_t cur_tx = g_pk.tx_id;
        GMainContext *ctx = g_pk.ctx ? g_main_context_ref(g_pk.ctx) : NULL;
        pthread_mutex_unlock(&g_pk.mu);
        /* Attach a real idle GSource so session teardown/restart is truly deferred outside `completed` emission! */
        if (ctx) {
            GSource *src = g_idle_source_new();
            g_source_set_callback(src, pk_restart_session_idle, (gpointer)(uintptr_t)cur_tx, NULL);
            g_source_attach(src, ctx);
            g_source_unref(src);
            g_main_context_unref(ctx);
        }
        pk_signal_ui();
        return;
    }

    GTask *t = g_pk.task;
    g_pk.task = NULL;
    pk_cleanup_tx();
    pthread_mutex_lock(&g_pk.mu);
    g_pk.state = 4;
    g_pk.seq++;
    pthread_mutex_unlock(&g_pk.mu);
    g_task_return_new_error(t, POLKIT_ERROR, POLKIT_ERROR_CANCELLED, "Authentication cancelled or failed");
    g_object_unref(t);
    pk_signal_ui();
}

static void pk_start_session(void) {
    pk_cleanup_session_only();
    if (!g_pk.identity || !g_pk.cookie) return;
    g_pk.session = polkit_agent_session_new(g_pk.identity, g_pk.cookie);
    g_signal_connect(g_pk.session, "request", G_CALLBACK(on_session_request), NULL);
    g_signal_connect(g_pk.session, "show-error", G_CALLBACK(on_session_show_error), NULL);
    g_signal_connect(g_pk.session, "show-info", G_CALLBACK(on_session_show_info), NULL);
    g_signal_connect(g_pk.session, "completed", G_CALLBACK(on_session_completed), NULL);
    polkit_agent_session_initiate(g_pk.session);
}

static gboolean pk_cancel_on_loop(gpointer data) {
    uint32_t cancel_tx = (uint32_t)(uintptr_t)data;
    pthread_mutex_lock(&g_pk.mu);
    uint32_t cur_tx = g_pk.tx_id;
    pthread_mutex_unlock(&g_pk.mu);
    /* Generation guard: ignore stale/duplicate cancels from an earlier transaction! */
    if (cancel_tx != 0 && cancel_tx != cur_tx) {
        return G_SOURCE_REMOVE;
    }
    if (g_pk.session) {
        polkit_agent_session_cancel(g_pk.session);
    }
    if (g_pk.task) {
        GTask *t = g_pk.task;
        g_pk.task = NULL;
        pk_cleanup_tx();
        pthread_mutex_lock(&g_pk.mu);
        g_pk.state = 4;
        g_pk.seq++;
        pthread_mutex_unlock(&g_pk.mu);
        g_task_return_new_error(t, POLKIT_ERROR, POLKIT_ERROR_CANCELLED, "Authentication cancelled");
        g_object_unref(t);
        pk_signal_ui();
    }
    return G_SOURCE_REMOVE;
}

static void on_polkit_cancelled(GCancellable *cancellable, gpointer user_data) {
    (void)cancellable;
    uint32_t tx = (uint32_t)(uintptr_t)user_data;
    pthread_mutex_lock(&g_pk.mu);
    GMainContext *ctx = g_pk.ctx ? g_main_context_ref(g_pk.ctx) : NULL;
    pthread_mutex_unlock(&g_pk.mu);
    if (ctx) {
        g_main_context_invoke(ctx, pk_cancel_on_loop, (gpointer)(uintptr_t)tx);
        g_main_context_unref(ctx);
    }
}

static void dms_polkit_initiate_auth(
    PolkitAgentListener *listener,
    const gchar *action_id,
    const gchar *message,
    const gchar *icon_name,
    PolkitDetails *details,
    const gchar *cookie,
    GList *identities,
    GCancellable *cancellable,
    GAsyncReadyCallback callback,
    gpointer user_data
) {
    (void)icon_name; (void)details;
    GTask *task = g_task_new(listener, cancellable, callback, user_data);

    if (g_pk.task != NULL) {
        g_task_return_new_error(task, POLKIT_ERROR, POLKIT_ERROR_FAILED, "Another authentication request is already active");
        g_object_unref(task);
        return;
    }

    PolkitIdentity *picked = NULL;
    uid_t my_uid = geteuid();
    for (GList *l = identities; l != NULL; l = l->next) {
        PolkitIdentity *id = POLKIT_IDENTITY(l->data);
        if (POLKIT_IS_UNIX_USER(id)) {
            if ((uid_t)polkit_unix_user_get_uid(POLKIT_UNIX_USER(id)) == my_uid) {
                picked = id;
                break;
            }
            if (!picked) picked = id;
        }
    }
    if (!picked && identities) {
        picked = POLKIT_IDENTITY(identities->data);
    }
    if (!picked) {
        g_task_return_new_error(task, POLKIT_ERROR, POLKIT_ERROR_FAILED, "No Polkit identity available");
        g_object_unref(task);
        return;
    }

    char uname[128] = "user";
    if (POLKIT_IS_UNIX_USER(picked)) {
        const gchar *nm = polkit_unix_user_get_name(POLKIT_UNIX_USER(picked));
        if (nm && nm[0]) {
            pk_copy_str(uname, sizeof(uname), nm);
        } else {
            struct passwd pwd, *res = NULL;
            char pbuf[2048];
            if (getpwuid_r((uid_t)polkit_unix_user_get_uid(POLKIT_UNIX_USER(picked)), &pwd, pbuf, sizeof(pbuf), &res) == 0 && res && res->pw_name) {
                pk_copy_str(uname, sizeof(uname), res->pw_name);
            }
        }
    }

    g_pk.task = task;
    g_pk.identity = g_object_ref(picked);
    g_pk.cookie = g_strdup(cookie ? cookie : "");
    g_pk.retries = 0;
    pthread_mutex_lock(&g_pk.mu);
    g_pk.tx_id++;
    if (g_pk.tx_id == 0) g_pk.tx_id = 1;
    uint32_t cur_tx = g_pk.tx_id;
    g_pk.state = 1;
    g_pk.echo_on = 0;
    pk_copy_str(g_pk.action_id, sizeof(g_pk.action_id), action_id ? action_id : "");
    pk_copy_str(g_pk.message, sizeof(g_pk.message), message ? message : "Authentication is required");
    pk_copy_str(g_pk.username, sizeof(g_pk.username), uname);
    pk_copy_str(g_pk.prompt, sizeof(g_pk.prompt), "Password:");
    g_pk.error_msg[0] = '\0';
    g_pk.seq++;
    pthread_mutex_unlock(&g_pk.mu);

    if (cancellable) {
        g_pk.cancellable = g_object_ref(cancellable);
        g_pk.cancel_id = g_cancellable_connect(cancellable, G_CALLBACK(on_polkit_cancelled), (gpointer)(uintptr_t)cur_tx, NULL);
    }

    pk_start_session();
    pk_signal_ui();
}

static gboolean dms_polkit_initiate_auth_finish(
    PolkitAgentListener *listener,
    GAsyncResult *res,
    GError **error
) {
    (void)listener;
    return g_task_propagate_boolean(G_TASK(res), error);
}

static void dms_polkit_listener_init(DmsPolkitListener *self) { (void)self; }

static void dms_polkit_listener_class_init(DmsPolkitListenerClass *klass) {
    PolkitAgentListenerClass *lclass = POLKIT_AGENT_LISTENER_CLASS(klass);
    lclass->initiate_authentication = dms_polkit_initiate_auth;
    lclass->initiate_authentication_finish = dms_polkit_initiate_auth_finish;
}

static void *pk_thread_main(void *arg) {
    (void)arg;
    GMainContext *ctx = g_main_context_new();
    g_main_context_push_thread_default(ctx);
    GMainLoop *loop = g_main_loop_new(ctx, FALSE);

    GError *err = NULL;
    PolkitSubject *subj = polkit_unix_session_new_for_process_sync((gint)getpid(), NULL, &err);
    if (!subj) {
        if (err) { g_error_free(err); err = NULL; }
        subj = polkit_unix_process_new_for_owner((gint)getpid(), 0, (gint)geteuid());
    }

    DmsPolkitListener *listener = g_object_new(DMS_TYPE_POLKIT_LISTENER, NULL);
    gpointer reg = NULL;
    if (subj) {
        reg = polkit_agent_listener_register(
            POLKIT_AGENT_LISTENER(listener),
            POLKIT_AGENT_REGISTER_FLAGS_NONE,
            subj,
            "/org/dms/PolicyKit1/AuthenticationAgent",
            NULL,
            &err
        );
        if (err) { g_error_free(err); err = NULL; }
        g_object_unref(subj);
    }

    pthread_mutex_lock(&g_pk.mu);
    g_pk.ctx = ctx;
    g_pk.loop = loop;
    g_pk.reg_handle = reg;
    int already_stopped = g_pk.stop_requested;
    pthread_mutex_unlock(&g_pk.mu);

    if (reg && !already_stopped) {
        g_main_loop_run(loop);
    }
    if (reg) {
        polkit_agent_listener_unregister(reg);
    }
    pk_cleanup_tx();
    pthread_mutex_lock(&g_pk.mu);
    g_pk.ctx = NULL;
    g_pk.loop = NULL;
    g_pk.reg_handle = NULL;
    pthread_mutex_unlock(&g_pk.mu);

    g_object_unref(listener);
    g_main_loop_unref(loop);
    g_main_context_pop_thread_default(ctx);
    g_main_context_unref(ctx);
    return NULL;
}

typedef struct {
    char *pw;
    size_t len;
    uint32_t tx_id;
} PkSubmitArg;

static void pk_submit_free(gpointer data) {
    PkSubmitArg *a = (PkSubmitArg *)data;
    if (!a) return;
    if (a->pw) {
        explicit_bzero(a->pw, a->len + 1);
        free(a->pw);
    }
    free(a);
}

static gboolean pk_submit_on_loop(gpointer data) {
    PkSubmitArg *a = (PkSubmitArg *)data;
    pthread_mutex_lock(&g_pk.mu);
    uint32_t cur_tx = g_pk.tx_id;
    pthread_mutex_unlock(&g_pk.mu);
    if (a && a->pw && (a->tx_id == 0 || a->tx_id == cur_tx)) {
        if (g_pk.session) {
            polkit_agent_session_response(g_pk.session, a->pw);
        } else {
            pthread_mutex_lock(&g_pk.mu);
            if (g_pk.tx_id == cur_tx && g_pk.state == 2) {
                g_pk.state = 1;
                pk_copy_str(g_pk.error_msg, sizeof(g_pk.error_msg), "Authentication session busy. Please try again.");
                g_pk.seq++;
            }
            pthread_mutex_unlock(&g_pk.mu);
            pk_signal_ui();
        }
    }
    return G_SOURCE_REMOVE;
}

/* ── Public FFI functions ── */

int32_t dms_polkit_start(void) {
    pthread_mutex_lock(&g_pk.mu);
    if (g_pk.started) {
        int fd = g_pk.evfd;
        pthread_mutex_unlock(&g_pk.mu);
        return fd;
    }
    g_pk.evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (g_pk.evfd < 0) {
        pthread_mutex_unlock(&g_pk.mu);
        return -1;
    }
    g_pk.started = 1;
    g_pk.stop_requested = 0;
    g_pk.state = 0;
    g_pk.seq = 0;
    int fd = g_pk.evfd;
    pthread_mutex_unlock(&g_pk.mu);

    if (pthread_create(&g_pk.thread, NULL, pk_thread_main, NULL) != 0) {
        pthread_mutex_lock(&g_pk.mu);
        close(g_pk.evfd);
        g_pk.evfd = -1;
        g_pk.started = 0;
        pthread_mutex_unlock(&g_pk.mu);
        return -1;
    }
    return fd;
}

void dms_polkit_drain_eventfd(void) {
    if (g_pk.evfd >= 0) {
        uint64_t val = 0;
        ssize_t r = read(g_pk.evfd, &val, sizeof(val));
        (void)r;
    }
}

int32_t dms_polkit_state(void) {
    pthread_mutex_lock(&g_pk.mu);
    int st = g_pk.state;
    pthread_mutex_unlock(&g_pk.mu);
    return st;
}

uint32_t dms_polkit_seq(void) {
    pthread_mutex_lock(&g_pk.mu);
    uint32_t s = g_pk.seq;
    pthread_mutex_unlock(&g_pk.mu);
    return s;
}

uint32_t dms_polkit_tx_id(void) {
    pthread_mutex_lock(&g_pk.mu);
    uint32_t t = g_pk.tx_id;
    pthread_mutex_unlock(&g_pk.mu);
    return t;
}

int32_t dms_polkit_echo_on(void) {
    pthread_mutex_lock(&g_pk.mu);
    int e = g_pk.echo_on;
    pthread_mutex_unlock(&g_pk.mu);
    return e;
}

/* field: 0=message, 1=username, 2=prompt, 3=error, 4=action_id */
int32_t dms_polkit_read_field(int32_t field, uint8_t *out, size_t out_cap) {
    if (!out || out_cap == 0) return 0;
    pthread_mutex_lock(&g_pk.mu);
    const char *src = "";
    switch (field) {
        case 0: src = g_pk.message; break;
        case 1: src = g_pk.username; break;
        case 2: src = g_pk.prompt; break;
        case 3: src = g_pk.error_msg; break;
        case 4: src = g_pk.action_id; break;
        default: src = ""; break;
    }
    size_t n = strlen(src);
    if (n > out_cap) n = out_cap;
    if (n > 0) memcpy(out, src, n);
    pthread_mutex_unlock(&g_pk.mu);
    return (int32_t)n;
}

int32_t dms_polkit_submit_password(const uint8_t *pw, size_t pw_len) {
    /* Allocate and copy BEFORE transitioning state so OOM never leaves agent stuck in state 2! */
    PkSubmitArg *a = (PkSubmitArg *)malloc(sizeof(PkSubmitArg));
    if (!a) return 0;
    a->pw = (char *)malloc(pw_len + 1);
    if (!a->pw) { free(a); return 0; }
    if (pw && pw_len > 0) memcpy(a->pw, pw, pw_len);
    a->pw[pw_len] = '\0';
    a->len = pw_len;

    pthread_mutex_lock(&g_pk.mu);
    GMainContext *ctx = g_pk.ctx ? g_main_context_ref(g_pk.ctx) : NULL;
    if (!ctx || g_pk.state != 1) {
        pthread_mutex_unlock(&g_pk.mu);
        if (ctx) g_main_context_unref(ctx);
        pk_submit_free(a);
        return 0;
    }
    a->tx_id = g_pk.tx_id;
    g_pk.state = 2;
    g_pk.error_msg[0] = '\0';
    g_pk.seq++;
    pthread_mutex_unlock(&g_pk.mu);

    /* GDestroyNotify ensures password is ALWAYS explicit_bzero'd + freed even if loop exits early! */
    g_main_context_invoke_full(ctx, G_PRIORITY_DEFAULT, pk_submit_on_loop, a, pk_submit_free);
    g_main_context_unref(ctx);
    return 1;
}

void dms_polkit_cancel(void) {
    pthread_mutex_lock(&g_pk.mu);
    GMainContext *ctx = g_pk.ctx ? g_main_context_ref(g_pk.ctx) : NULL;
    uint32_t cancel_tx = g_pk.tx_id;
    if (g_pk.state == 1 || g_pk.state == 2) {
        g_pk.state = 4;
        g_pk.seq++;
    }
    pthread_mutex_unlock(&g_pk.mu);
    if (ctx) {
        if (cancel_tx != 0) {
            g_main_context_invoke(ctx, pk_cancel_on_loop, (gpointer)(uintptr_t)cancel_tx);
        }
        g_main_context_unref(ctx);
    }
}

void dms_polkit_ack_done(void) {
    pthread_mutex_lock(&g_pk.mu);
    if (g_pk.state == 3 || g_pk.state == 4) {
        g_pk.state = 0;
    }
    pthread_mutex_unlock(&g_pk.mu);
}

static gboolean pk_quit_on_loop(gpointer data) {
    (void)data;
    if (g_pk.loop) g_main_loop_quit(g_pk.loop);
    return G_SOURCE_REMOVE;
}

void dms_polkit_stop(void) {
    pthread_mutex_lock(&g_pk.mu);
    if (!g_pk.started) {
        pthread_mutex_unlock(&g_pk.mu);
        return;
    }
    GMainContext *ctx = g_pk.ctx ? g_main_context_ref(g_pk.ctx) : NULL;
    g_pk.stop_requested = 1;
    g_pk.started = 0;
    pthread_mutex_unlock(&g_pk.mu);

    if (ctx) {
        g_main_context_invoke(ctx, pk_quit_on_loop, NULL);
        g_main_context_unref(ctx);
    }
    pthread_join(g_pk.thread, NULL);

    pthread_mutex_lock(&g_pk.mu);
    if (g_pk.evfd >= 0) {
        close(g_pk.evfd);
        g_pk.evfd = -1;
    }
    pthread_mutex_unlock(&g_pk.mu);
}
