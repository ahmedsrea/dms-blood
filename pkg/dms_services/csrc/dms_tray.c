#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/eventfd.h>
#include <png.h>
#include <gio/gio.h>

#define MAX_TRAY_ITEMS 32
#define MAX_MENU_ITEMS 128
#define MAX_MENU_TREE_NODES 512
#define MAX_MENU_DEPTH 4
#define MENU_LABEL_CAP 192
#define TRAY_MENU_ABOUT_TIMEOUT_MS 400
#define TRAY_MENU_LAYOUT_TIMEOUT_MS 800

typedef struct {
    int32_t id;
    int32_t parent;
    char label[MENU_LABEL_CAP];
    int enabled;
    int is_sep;
    int has_children;
    int has_toggle;
    int checked;
    int is_radio;
} SniMenuItem;

typedef struct {
    int32_t id;
    char label[MENU_LABEL_CAP];
    int enabled;
    int is_sep;
    int has_toggle;
    int checked;
    int is_radio;
    int32_t first_child;
    int32_t next_sibling;
} TempMenuNode;

typedef struct {
    int active;
    char bus_name[192];
    char unique_owner[192];
    char obj_path[192];
    char menu_path[192];
    char id[128];
    char title[192];
    char icon_name[256];
} SniItem;

typedef struct {
    char bus_name[192];
    char menu_path[192];
    int32_t app_index;
    uint32_t req_id;
} TrayMenuFetchArg;

typedef struct {
    TrayMenuFetchArg *arg;
    GDBusConnection *conn;
} TrayMenuFetchCall;

typedef struct {
    pthread_mutex_t mu;
    int started;
    int stop_requested;
    int evfd;
    pthread_t thread;
    GMainContext *ctx;
    GMainLoop *loop;
    GDBusConnection *conn;
    guint owner_id;
    guint reg_id;
    guint name_watch_sub;
    guint sni_sig_sub;
    uint32_t seq;
    SniItem items[MAX_TRAY_ITEMS];
    SniMenuItem menu_items[MAX_MENU_ITEMS];
    int menu_count;
    uint32_t menu_seq;
    uint32_t menu_req_seq;
    int pending_menu_valid;
    int32_t pending_menu_index;
    int32_t menu_app_index;
} TrayState;

static TrayState g_tray = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .evfd = -1,
    .pending_menu_valid = 0,
    .pending_menu_index = -1,
};

static gboolean tray_fetch_menu_on_loop(gpointer data);

static void tray_signal_ui(void) {
    if (g_tray.evfd >= 0) {
        uint64_t one = 1;
        ssize_t r = write(g_tray.evfd, &one, sizeof(one));
        (void)r;
    }
}

static const char *WATCHER_XML =
"<node>"
"  <interface name='org.kde.StatusNotifierWatcher'>"
"    <method name='RegisterStatusNotifierItem'>"
"      <arg name='service' type='s' direction='in'/>"
"    </method>"
"    <method name='RegisterStatusNotifierHost'>"
"      <arg name='service' type='s' direction='in'/>"
"    </method>"
"    <property name='RegisteredStatusNotifierItems' type='as' access='read'/>"
"    <property name='IsStatusNotifierHostRegistered' type='b' access='read'/>"
"    <property name='ProtocolVersion' type='i' access='read'/>"
"    <signal name='StatusNotifierItemRegistered'>"
"      <arg name='service' type='s'/>"
"    </signal>"
"    <signal name='StatusNotifierItemUnregistered'>"
"      <arg name='service' type='s'/>"
"    </signal>"
"    <signal name='StatusNotifierHostRegistered'/>"
"  </interface>"
"</node>";

static void copy_str(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* Copy the D-Bus names for active tray app `index` into caller buffers. Caller holds g_tray.mu. */
static int tray_resolve_item_locked(
    int32_t index,
    char *bus,
    size_t bus_cap,
    char *menu_path,
    size_t menu_path_cap
) {
    if (index < 0) return 0;
    int cur = 0;
    for (int i = 0; i < MAX_TRAY_ITEMS; i++) {
        if (!g_tray.items[i].active) continue;
        if (cur == index) {
            copy_str(bus, bus_cap, g_tray.items[i].bus_name);
            copy_str(menu_path, menu_path_cap, g_tray.items[i].menu_path);
            return bus[0] && menu_path[0];
        }
        cur++;
    }
    return 0;
}

typedef struct {
    char bus_name[192];
    char obj_path[192];
} SniQueryTarget;

static int tray_file_exists(const char *p) {
    struct stat st;
    return (p && p[0] && stat(p, &st) == 0 && S_ISREG(st.st_mode)) ? 1 : 0;
}

static void resolve_sni_icon(const char *theme_path, const char *icon_s, const char *id_s, char *out, size_t out_cap) {
    const char *base = (icon_s && icon_s[0]) ? icon_s : id_s;
    if (!base || !base[0]) return;
    if (base[0] == '/' && tray_file_exists(base)) {
        copy_str(out, out_cap, base);
        return;
    }
    if (theme_path && theme_path[0]) {
        const char *pats[] = {
            "%s/%s.svg",
            "%s/%s.png",
            "%s/%s",
            "%s/hicolor/symbolic/apps/%s.svg",
            "%s/hicolor/scalable/apps/%s.svg",
            "%s/hicolor/48x48/apps/%s.png",
            "%s/hicolor/32x32/apps/%s.png",
            "%s/hicolor/24x24/apps/%s.png",
            "%s/hicolor/22x22/apps/%s.png",
        };
        char cand[512];
        for (size_t i = 0; i < sizeof(pats) / sizeof(pats[0]); i++) {
            snprintf(cand, sizeof(cand), pats[i], theme_path, base);
            if (tray_file_exists(cand)) {
                copy_str(out, out_cap, cand);
                return;
            }
        }
    }
    copy_str(out, out_cap, base);
}

static int ensure_sni_cache_dir(char *out_dir, size_t cap) {
    const char *rt = getenv("XDG_RUNTIME_DIR");
    const char *cache = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    char parent[256] = {0};
    if (rt && rt[0] == '/') {
        snprintf(parent, sizeof(parent), "%s/dms-blood", rt);
        snprintf(out_dir, cap, "%s/dms-blood/sni", rt);
    } else if (cache && cache[0] == '/') {
        snprintf(parent, sizeof(parent), "%s/dms-blood", cache);
        snprintf(out_dir, cap, "%s/dms-blood/sni", cache);
    } else if (home && home[0] == '/') {
        snprintf(parent, sizeof(parent), "%s/.cache/dms-blood", home);
        snprintf(out_dir, cap, "%s/.cache/dms-blood/sni", home);
    } else {
        return 0;
    }
    mkdir(parent, 0700);
    mkdir(out_dir, 0700);
    struct stat st;
    if (lstat(out_dir, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid()) {
        return 0;
    }
    chmod(out_dir, 0700);
    return 1;
}

static int save_sni_pixmap_png(const char *bus_name, GVariant *pixmaps_var, char *out, size_t out_cap) {
    if (!pixmaps_var || !g_variant_is_of_type(pixmaps_var, G_VARIANT_TYPE("a(iiay)"))) return 0;
    gsize best_area = 0;
    int32_t best_w = 0, best_h = 0;
    const uint8_t *best_data = NULL;
    gsize best_len = 0;
    GVariant *best_bytes = NULL;

    GVariantIter it;
    g_variant_iter_init(&it, pixmaps_var);
    int32_t w = 0, h = 0;
    GVariant *ay = NULL;
    while (g_variant_iter_loop(&it, "(ii@ay)", &w, &h, &ay)) {
        if (w <= 0 || h <= 0 || w > 256 || h > 256 || !ay) continue;
        gsize nbytes = 0;
        const uint8_t *raw = (const uint8_t *)g_variant_get_fixed_array(ay, &nbytes, 1);
        gsize need = (gsize)w * (gsize)h * 4u;
        if (!raw || nbytes < need) continue;
        gsize area = (gsize)w * (gsize)h;
        if (area > best_area) {
            if (best_bytes) g_variant_unref(best_bytes);
            best_bytes = g_variant_ref(ay);
            best_area = area;
            best_w = w;
            best_h = h;
            best_data = raw;
            best_len = need;
        }
    }
    if (!best_bytes || !best_data || best_len == 0) return 0;

    char dir[256] = {0};
    if (!ensure_sni_cache_dir(dir, sizeof(dir))) {
        g_variant_unref(best_bytes);
        return 0;
    }

    /* Full-content + dimension FNV-1a hash (eliminates icon collisions!) */
    uint64_t hash = 14695981039346656037ULL;
    hash ^= (uint64_t)(uint32_t)best_w; hash *= 1099511628211ULL;
    hash ^= (uint64_t)(uint32_t)best_h; hash *= 1099511628211ULL;
    for (const char *p = bus_name ? bus_name : "sni"; *p; p++) {
        hash ^= (uint8_t)(*p);
        hash *= 1099511628211ULL;
    }
    for (gsize i = 0; i < best_len; i++) {
        hash ^= best_data[i];
        hash *= 1099511628211ULL;
    }

    char path[320];
    snprintf(path, sizeof(path), "%s/sni-%dx%d-%016llx.png", dir, best_w, best_h, (unsigned long long)hash);
    struct stat ex_st;
    if (lstat(path, &ex_st) == 0 && S_ISREG(ex_st.st_mode) && ex_st.st_uid == geteuid()) {
        g_variant_unref(best_bytes);
        copy_str(out, out_cap, path);
        return 1;
    }

    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        g_variant_unref(best_bytes);
        return 0;
    }
    FILE *fp = fdopen(fd, "wb");
    if (!fp) {
        close(fd);
        unlink(path);
        g_variant_unref(best_bytes);
        return 0;
    }
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop info = png ? png_create_info_struct(png) : NULL;
    uint8_t *rgba = (uint8_t *)malloc((size_t)best_w * (size_t)best_h * 4u);
    int ok = 0;
    if (png && info && rgba && setjmp(png_jmpbuf(png)) == 0) {
        /* SNI IconPixmap is network byte order (big-endian ARGB32: [A, R, G, B]) -> convert to RGBA for libpng */
        for (gsize i = 0; i < best_len; i += 4) {
            rgba[i + 0] = best_data[i + 1];
            rgba[i + 1] = best_data[i + 2];
            rgba[i + 2] = best_data[i + 3];
            rgba[i + 3] = best_data[i + 0];
        }
        png_init_io(png, fp);
        png_set_IHDR(png, info, (png_uint_32)best_w, (png_uint_32)best_h, 8, PNG_COLOR_TYPE_RGBA,
                     PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_BASE, PNG_FILTER_TYPE_BASE);
        png_write_info(png, info);
        for (int32_t y = 0; y < best_h; y++) {
            png_write_row(png, rgba + (size_t)y * (size_t)best_w * 4u);
        }
        png_write_end(png, NULL);
        ok = 1;
    }
    if (rgba) free(rgba);
    if (png) png_destroy_write_struct(&png, info ? &info : NULL);
    fclose(fp);
    g_variant_unref(best_bytes);
    if (ok) {
        copy_str(out, out_cap, path);
        return 1;
    }
    remove(path);
    return 0;
}

static void on_sni_props_ready(GObject *src, GAsyncResult *res, gpointer user_data) {
    SniQueryTarget *qt = (SniQueryTarget *)user_data;
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (err) {
        g_error_free(err);
        free(qt);
        return;
    }
    if (!ret) {
        free(qt);
        return;
    }

    char id_s[128] = {0};
    char title_s[192] = {0};
    char icon_s[256] = {0};
    char theme_path_s[256] = {0};
    char menu_path_s[192] = {0};
    char pixmap_png[256] = {0};
    GVariant *dict = g_variant_get_child_value(ret, 0);
    if (dict) {
        GVariantIter iter;
        gchar *key = NULL;
        GVariant *val = NULL;
        g_variant_iter_init(&iter, dict);
        while (g_variant_iter_loop(&iter, "{sv}", &key, &val)) {
            if (!key || !val) continue;
            if (g_variant_is_of_type(val, G_VARIANT_TYPE_STRING)) {
                const gchar *s = g_variant_get_string(val, NULL);
                if (strcmp(key, "Id") == 0) copy_str(id_s, sizeof(id_s), s);
                else if (strcmp(key, "Title") == 0) copy_str(title_s, sizeof(title_s), s);
                else if (strcmp(key, "IconName") == 0) copy_str(icon_s, sizeof(icon_s), s);
                else if (strcmp(key, "IconThemePath") == 0) copy_str(theme_path_s, sizeof(theme_path_s), s);
            } else if (g_variant_is_of_type(val, G_VARIANT_TYPE_OBJECT_PATH) && strcmp(key, "Menu") == 0) {
                copy_str(menu_path_s, sizeof(menu_path_s), g_variant_get_string(val, NULL));
            } else if (strcmp(key, "IconPixmap") == 0) {
                save_sni_pixmap_png(qt->bus_name, val, pixmap_png, sizeof(pixmap_png));
            }
        }
        g_variant_unref(dict);
    }
    g_variant_unref(ret);

    char resolved_icon[256] = {0};
    resolve_sni_icon(theme_path_s, icon_s, id_s, resolved_icon, sizeof(resolved_icon));
    if (pixmap_png[0] && (!icon_s[0] || !tray_file_exists(resolved_icon))) {
        copy_str(resolved_icon, sizeof(resolved_icon), pixmap_png);
    }

    pthread_mutex_lock(&g_tray.mu);
    for (int i = 0; i < MAX_TRAY_ITEMS; i++) {
        if (g_tray.items[i].active && strcmp(g_tray.items[i].bus_name, qt->bus_name) == 0) {
            copy_str(g_tray.items[i].id, sizeof(g_tray.items[i].id), id_s);
            copy_str(g_tray.items[i].title, sizeof(g_tray.items[i].title), title_s[0] ? title_s : (id_s[0] ? id_s : qt->bus_name));
            copy_str(g_tray.items[i].menu_path, sizeof(g_tray.items[i].menu_path), menu_path_s);
            copy_str(g_tray.items[i].icon_name, sizeof(g_tray.items[i].icon_name), resolved_icon);
            g_tray.seq++;
            break;
        }
    }
    pthread_mutex_unlock(&g_tray.mu);
    tray_signal_ui();
    free(qt);
}

static void on_sni_owner_ready(GObject *src, GAsyncResult *res, gpointer user_data) {
    char *bus_name = (char *)user_data;
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (err) {
        g_error_free(err);
    } else if (ret) {
        const gchar *owner = NULL;
        g_variant_get(ret, "(&s)", &owner);
        if (owner && owner[0] && bus_name) {
            pthread_mutex_lock(&g_tray.mu);
            for (int i = 0; i < MAX_TRAY_ITEMS; i++) {
                if (g_tray.items[i].active && strcmp(g_tray.items[i].bus_name, bus_name) == 0
                    && g_tray.items[i].unique_owner[0] == '\0') {
                    copy_str(g_tray.items[i].unique_owner, sizeof(g_tray.items[i].unique_owner), owner);
                }
            }
            pthread_mutex_unlock(&g_tray.mu);
        }
        g_variant_unref(ret);
    }
    free(bus_name);
}

static int register_sni_item(const char *bus_name, const char *obj_path, const char *unique_owner) {
    if (!bus_name || !bus_name[0]) return 0;
    if (!obj_path || !obj_path[0]) obj_path = "/StatusNotifierItem";

    pthread_mutex_lock(&g_tray.mu);
    int idx = -1;
    for (int i = 0; i < MAX_TRAY_ITEMS; i++) {
        if (g_tray.items[i].active && strcmp(g_tray.items[i].bus_name, bus_name) == 0) {
            idx = i;
            break;
        }
        if (!g_tray.items[i].active && idx < 0) {
            idx = i;
        }
    }
    if (idx < 0) {
        pthread_mutex_unlock(&g_tray.mu);
        return 0;
    }
    g_tray.items[idx].active = 1;
    copy_str(g_tray.items[idx].bus_name, sizeof(g_tray.items[idx].bus_name), bus_name);
    if (unique_owner && unique_owner[0]) {
        copy_str(g_tray.items[idx].unique_owner, sizeof(g_tray.items[idx].unique_owner), unique_owner);
    } else if (bus_name[0] == ':') {
        copy_str(g_tray.items[idx].unique_owner, sizeof(g_tray.items[idx].unique_owner), bus_name);
    }
    int need_owner_lookup = (g_tray.items[idx].unique_owner[0] == '\0' && bus_name[0] != ':');
    copy_str(g_tray.items[idx].obj_path, sizeof(g_tray.items[idx].obj_path), obj_path);
    if (!g_tray.items[idx].title[0]) copy_str(g_tray.items[idx].title, sizeof(g_tray.items[idx].title), bus_name);
    GDBusConnection *conn = g_tray.conn ? G_DBUS_CONNECTION(g_object_ref(g_tray.conn)) : NULL;
    pthread_mutex_unlock(&g_tray.mu);

    if (conn && need_owner_lookup) {
        char *bcopy = strdup(bus_name);
        if (bcopy) {
            g_dbus_connection_call(
                conn,
                "org.freedesktop.DBus",
                "/org/freedesktop/DBus",
                "org.freedesktop.DBus",
                "GetNameOwner",
                g_variant_new("(s)", bus_name),
                G_VARIANT_TYPE("(s)"),
                G_DBUS_CALL_FLAGS_NONE,
                1000,
                NULL,
                on_sni_owner_ready,
                bcopy
            );
        }
    }

    if (conn) {
        SniQueryTarget *qt = (SniQueryTarget *)calloc(1, sizeof(SniQueryTarget));
        if (qt) {
            copy_str(qt->bus_name, sizeof(qt->bus_name), bus_name);
            copy_str(qt->obj_path, sizeof(qt->obj_path), obj_path);
            g_dbus_connection_call(
                conn,
                bus_name,
                obj_path,
                "org.freedesktop.DBus.Properties",
                "GetAll",
                g_variant_new("(s)", "org.kde.StatusNotifierItem"),
                G_VARIANT_TYPE("(a{sv})"),
                G_DBUS_CALL_FLAGS_NONE,
                1500,
                NULL,
                on_sni_props_ready,
                qt
            );
        }
        g_object_unref(conn);
    }
    return 1;
}

static void handle_watcher_call(
    GDBusConnection *conn,
    const gchar *sender,
    const gchar *obj_path,
    const gchar *iface,
    const gchar *method,
    GVariant *params,
    GDBusMethodInvocation *inv,
    gpointer user_data
) {
    (void)obj_path; (void)iface; (void)user_data;
    if (strcmp(method, "RegisterStatusNotifierItem") == 0) {
        const gchar *svc = NULL;
        g_variant_get(params, "(&s)", &svc);
        int ok = 0;
        if (svc && svc[0] == '/') {
            ok = register_sni_item(sender, svc, sender);
        } else if (svc && svc[0]) {
            ok = register_sni_item(svc, "/StatusNotifierItem", sender);
        }
        if (ok) {
            g_dbus_connection_emit_signal(
                conn, NULL, "/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher",
                "StatusNotifierItemRegistered", g_variant_new("(s)", svc ? svc : sender), NULL
            );
        }
        g_dbus_method_invocation_return_value(inv, NULL);
        return;
    }
    if (strcmp(method, "RegisterStatusNotifierHost") == 0) {
        g_dbus_connection_emit_signal(
            conn, NULL, "/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher",
            "StatusNotifierHostRegistered", NULL, NULL
        );
        g_dbus_method_invocation_return_value(inv, NULL);
        return;
    }
    g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD, "Unknown method");
}

static GVariant *handle_watcher_prop(
    GDBusConnection *conn,
    const gchar *sender,
    const gchar *obj_path,
    const gchar *iface,
    const gchar *prop,
    GError **error,
    gpointer user_data
) {
    (void)conn; (void)sender; (void)obj_path; (void)iface; (void)error; (void)user_data;
    if (strcmp(prop, "IsStatusNotifierHostRegistered") == 0) {
        return g_variant_new_boolean(TRUE);
    }
    if (strcmp(prop, "ProtocolVersion") == 0) {
        return g_variant_new_int32(0);
    }
    if (strcmp(prop, "RegisteredStatusNotifierItems") == 0) {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
        pthread_mutex_lock(&g_tray.mu);
        for (int i = 0; i < MAX_TRAY_ITEMS; i++) {
            if (g_tray.items[i].active) {
                char full[400];
                snprintf(full, sizeof(full), "%s%s", g_tray.items[i].bus_name, g_tray.items[i].obj_path);
                g_variant_builder_add(&b, "s", full);
            }
        }
        pthread_mutex_unlock(&g_tray.mu);
        return g_variant_builder_end(&b);
    }
    return NULL;
}

static const GDBusInterfaceVTable WATCHER_VTABLE = {
    .method_call = handle_watcher_call,
    .get_property = handle_watcher_prop,
    .set_property = NULL,
};

static void on_name_owner_changed(
    GDBusConnection *conn,
    const gchar *sender,
    const gchar *obj_path,
    const gchar *iface,
    const gchar *sig,
    GVariant *params,
    gpointer user_data
) {
    (void)conn; (void)sender; (void)obj_path; (void)iface; (void)sig; (void)user_data;
    const gchar *name = NULL, *old_owner = NULL, *new_owner = NULL;
    g_variant_get(params, "(&s&s&s)", &name, &old_owner, &new_owner);
    if (!name) return;
    if (new_owner && new_owner[0] == '\0') {
        int removed = 0;
        pthread_mutex_lock(&g_tray.mu);
        for (int i = 0; i < MAX_TRAY_ITEMS; i++) {
            if (g_tray.items[i].active && (
                    strcmp(g_tray.items[i].bus_name, name) == 0
                    || (g_tray.items[i].unique_owner[0] && strcmp(g_tray.items[i].unique_owner, name) == 0)
                    || (old_owner && old_owner[0] && (strcmp(g_tray.items[i].bus_name, old_owner) == 0
                        || (g_tray.items[i].unique_owner[0] && strcmp(g_tray.items[i].unique_owner, old_owner) == 0))))) {
                memset(&g_tray.items[i], 0, sizeof(g_tray.items[i]));
                g_tray.seq++;
                removed = 1;
            }
        }
        pthread_mutex_unlock(&g_tray.mu);
        if (removed) tray_signal_ui();
    } else if (strncmp(name, "org.kde.StatusNotifierItem-", 27) == 0 && new_owner && new_owner[0]) {
        register_sni_item(name, "/StatusNotifierItem", new_owner);
    }
}

static void on_sni_item_signal(
    GDBusConnection *conn,
    const gchar *sender,
    const gchar *obj_path,
    const gchar *iface,
    const gchar *sig,
    GVariant *params,
    gpointer user_data
) {
    (void)conn; (void)iface; (void)params; (void)user_data;
    if (!sender || !sig) return;
    if (strcmp(sig, "NewIcon") != 0
        && strcmp(sig, "NewTitle") != 0
        && strcmp(sig, "NewStatus") != 0
        && strcmp(sig, "NewAttentionIcon") != 0
        && strcmp(sig, "NewToolTip") != 0) {
        return;
    }
    char found_bus[192] = {0}, found_path[192] = {0}, found_owner[192] = {0};
    pthread_mutex_lock(&g_tray.mu);
    for (int i = 0; i < MAX_TRAY_ITEMS; i++) {
        if (!g_tray.items[i].active) continue;
        int owner_match = (strcmp(g_tray.items[i].bus_name, sender) == 0)
            || (g_tray.items[i].unique_owner[0] && strcmp(g_tray.items[i].unique_owner, sender) == 0);
        if (!owner_match) continue;
        if (obj_path && obj_path[0] && strcmp(g_tray.items[i].obj_path, obj_path) != 0) {
            if (!found_bus[0]) {
                copy_str(found_bus, sizeof(found_bus), g_tray.items[i].bus_name);
                copy_str(found_path, sizeof(found_path), g_tray.items[i].obj_path);
                copy_str(found_owner, sizeof(found_owner), sender);
            }
            continue;
        }
        copy_str(found_bus, sizeof(found_bus), g_tray.items[i].bus_name);
        copy_str(found_path, sizeof(found_path), g_tray.items[i].obj_path);
        copy_str(found_owner, sizeof(found_owner), sender);
        break;
    }
    pthread_mutex_unlock(&g_tray.mu);
    if (found_bus[0]) {
        register_sni_item(found_bus, found_path, found_owner);
    }
}

static void on_list_names_ready(GObject *src, GAsyncResult *res, gpointer user_data) {
    (void)user_data;
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (err) { g_error_free(err); return; }
    if (!ret) return;
    GVariantIter *iter = NULL;
    g_variant_get(ret, "(as)", &iter);
    const gchar *name = NULL;
    while (iter && g_variant_iter_loop(iter, "&s", &name)) {
        if (name && strncmp(name, "org.kde.StatusNotifierItem-", 27) == 0) {
            register_sni_item(name, "/StatusNotifierItem", NULL);
        }
    }
    if (iter) g_variant_iter_free(iter);
    g_variant_unref(ret);
}

static void *tray_thread_main(void *arg) {
    (void)arg;
    GMainContext *ctx = g_main_context_new();
    g_main_context_push_thread_default(ctx);
    GMainLoop *loop = g_main_loop_new(ctx, FALSE);

    GError *err = NULL;
    GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (err) { g_error_free(err); err = NULL; }

    GDBusNodeInfo *intro = g_dbus_node_info_new_for_xml(WATCHER_XML, NULL);
    guint reg_id = 0;
    guint owner_id = 0;
    guint sub_id = 0;
    guint sni_sub = 0;

    if (conn && intro) {
        reg_id = g_dbus_connection_register_object(
            conn, "/StatusNotifierWatcher", intro->interfaces[0], &WATCHER_VTABLE, NULL, NULL, NULL
        );
        owner_id = g_bus_own_name_on_connection(
            conn, "org.kde.StatusNotifierWatcher",
            (GBusNameOwnerFlags)(G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT | G_BUS_NAME_OWNER_FLAGS_REPLACE),
            NULL, NULL, NULL, NULL
        );
        sub_id = g_dbus_connection_signal_subscribe(
            conn, "org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged",
            "/org/freedesktop/DBus", NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_name_owner_changed, NULL, NULL
        );
        sni_sub = g_dbus_connection_signal_subscribe(
            conn, NULL, "org.kde.StatusNotifierItem", NULL,
            NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_sni_item_signal, NULL, NULL
        );
        g_dbus_connection_call(
            conn, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
            "ListNames", NULL, G_VARIANT_TYPE("(as)"), G_DBUS_CALL_FLAGS_NONE, 1500, NULL,
            on_list_names_ready, NULL
        );
    }

    TrayMenuFetchArg *pending_arg = NULL;
    GMainContext *pending_ctx = NULL;

    pthread_mutex_lock(&g_tray.mu);
    g_tray.ctx = ctx;
    g_tray.loop = loop;
    g_tray.conn = conn;
    g_tray.reg_id = reg_id;
    g_tray.owner_id = owner_id;
    g_tray.name_watch_sub = sub_id;
    g_tray.sni_sig_sub = sni_sub;
    int already_stopped = g_tray.stop_requested;
    if (g_tray.pending_menu_valid) {
        int32_t pidx = g_tray.pending_menu_index;
        g_tray.pending_menu_valid = 0;
        g_tray.pending_menu_index = -1;
        if (conn && !already_stopped) {
            TrayMenuFetchArg *a = (TrayMenuFetchArg *)calloc(1, sizeof(TrayMenuFetchArg));
            if (a && tray_resolve_item_locked(
                    pidx, a->bus_name, sizeof(a->bus_name), a->menu_path, sizeof(a->menu_path))) {
                a->app_index = pidx;
                a->req_id = ++g_tray.menu_req_seq;
                pending_arg = a;
                pending_ctx = g_main_context_ref(ctx);
            } else if (a) {
                free(a);
            }
        }
    }
    pthread_mutex_unlock(&g_tray.mu);

    if (pending_arg && pending_ctx) {
        g_main_context_invoke(pending_ctx, tray_fetch_menu_on_loop, pending_arg);
        g_main_context_unref(pending_ctx);
    }

    if (conn && !already_stopped) {
        g_main_loop_run(loop);
    }
    pthread_mutex_lock(&g_tray.mu);
    g_tray.ctx = NULL;
    g_tray.loop = NULL;
    g_tray.conn = NULL;
    pthread_mutex_unlock(&g_tray.mu);

    if (conn) {
        if (sni_sub) g_dbus_connection_signal_unsubscribe(conn, sni_sub);
        if (sub_id) g_dbus_connection_signal_unsubscribe(conn, sub_id);
        if (owner_id) g_bus_unown_name(owner_id);
        if (reg_id) g_dbus_connection_unregister_object(conn, reg_id);
        g_object_unref(conn);
    }
    if (intro) g_dbus_node_info_unref(intro);
    g_main_loop_unref(loop);
    g_main_context_pop_thread_default(ctx);
    g_main_context_unref(ctx);
    return NULL;
}

typedef struct {
    char bus_name[192];
    char obj_path[192];
    int32_t x;
    int32_t y;
} TrayActivateArg;

static gboolean tray_activate_on_loop(gpointer data) {
    TrayActivateArg *a = (TrayActivateArg *)data;
    if (g_tray.conn && a) {
        g_dbus_connection_call(
            g_tray.conn,
            a->bus_name,
            a->obj_path,
            "org.kde.StatusNotifierItem",
            "Activate",
            g_variant_new("(ii)", a->x, a->y),
            NULL,
            G_DBUS_CALL_FLAGS_NONE,
            1500,
            NULL,
            NULL,
            NULL
        );
    }
    return G_SOURCE_REMOVE;
}

int32_t dms_tray_start(void) {
    pthread_mutex_lock(&g_tray.mu);
    if (g_tray.started) {
        pthread_mutex_unlock(&g_tray.mu);
        return 1;
    }
    g_tray.evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    g_tray.started = 1;
    g_tray.stop_requested = 0;
    g_tray.pending_menu_valid = 0;
    g_tray.pending_menu_index = -1;
    g_tray.seq = 1;
    pthread_mutex_unlock(&g_tray.mu);
    if (pthread_create(&g_tray.thread, NULL, tray_thread_main, NULL) != 0) {
        pthread_mutex_lock(&g_tray.mu);
        if (g_tray.evfd >= 0) { close(g_tray.evfd); g_tray.evfd = -1; }
        g_tray.started = 0;
        pthread_mutex_unlock(&g_tray.mu);
        return 0;
    }
    return 1;
}

int32_t dms_tray_eventfd(void) {
    pthread_mutex_lock(&g_tray.mu);
    int fd = g_tray.evfd;
    pthread_mutex_unlock(&g_tray.mu);
    return fd;
}

void dms_tray_drain_eventfd(void) {
    if (g_tray.evfd >= 0) {
        uint64_t val = 0;
        ssize_t r = read(g_tray.evfd, &val, sizeof(val));
        (void)r;
    }
}

uint32_t dms_tray_seq(void) {
    pthread_mutex_lock(&g_tray.mu);
    uint32_t s = g_tray.seq;
    pthread_mutex_unlock(&g_tray.mu);
    return s;
}

int32_t dms_tray_count(void) {
    pthread_mutex_lock(&g_tray.mu);
    int c = 0;
    for (int i = 0; i < MAX_TRAY_ITEMS; i++) {
        if (g_tray.items[i].active) c++;
    }
    pthread_mutex_unlock(&g_tray.mu);
    return c;
}

/* field: 0=id, 1=title, 2=icon_name, 3=bus_name */
int32_t dms_tray_read_item(int32_t index, int32_t field, uint8_t *out, size_t out_cap) {
    if (!out || out_cap == 0 || index < 0) return 0;
    pthread_mutex_lock(&g_tray.mu);
    int cur = 0;
    const char *src = "";
    for (int i = 0; i < MAX_TRAY_ITEMS; i++) {
        if (!g_tray.items[i].active) continue;
        if (cur == index) {
            switch (field) {
                case 0: src = g_tray.items[i].id; break;
                case 1: src = g_tray.items[i].title; break;
                case 2: src = g_tray.items[i].icon_name; break;
                case 3: src = g_tray.items[i].bus_name; break;
                default: src = ""; break;
            }
            break;
        }
        cur++;
    }
    size_t n = strlen(src);
    if (n > out_cap) n = out_cap;
    if (n > 0) memcpy(out, src, n);
    pthread_mutex_unlock(&g_tray.mu);
    return (int32_t)n;
}

void dms_tray_activate(int32_t index, int32_t x, int32_t y) {
    if (index < 0) return;
    pthread_mutex_lock(&g_tray.mu);
    GMainContext *ctx = g_tray.ctx ? g_main_context_ref(g_tray.ctx) : NULL;
    TrayActivateArg *a = NULL;
    int cur = 0;
    for (int i = 0; i < MAX_TRAY_ITEMS; i++) {
        if (!g_tray.items[i].active) continue;
        if (cur == index) {
            a = (TrayActivateArg *)calloc(1, sizeof(TrayActivateArg));
            if (a) {
                copy_str(a->bus_name, sizeof(a->bus_name), g_tray.items[i].bus_name);
                copy_str(a->obj_path, sizeof(a->obj_path), g_tray.items[i].obj_path);
                a->x = x;
                a->y = y;
            }
            break;
        }
        cur++;
    }
    pthread_mutex_unlock(&g_tray.mu);
    if (ctx && a) {
        g_main_context_invoke_full(ctx, G_PRIORITY_DEFAULT, tray_activate_on_loop, a, free);
    } else if (a) {
        free(a);
    }
    if (ctx) g_main_context_unref(ctx);
}

static gboolean tray_quit_on_loop(gpointer data) {
    (void)data;
    if (g_tray.loop) g_main_loop_quit(g_tray.loop);
    return G_SOURCE_REMOVE;
}

void dms_tray_stop(void) {
    pthread_mutex_lock(&g_tray.mu);
    if (!g_tray.started) {
        pthread_mutex_unlock(&g_tray.mu);
        return;
    }
    GMainContext *ctx = g_tray.ctx ? g_main_context_ref(g_tray.ctx) : NULL;
    g_tray.stop_requested = 1;
    g_tray.started = 0;
    g_tray.pending_menu_valid = 0;
    g_tray.pending_menu_index = -1;
    pthread_mutex_unlock(&g_tray.mu);
    if (ctx) {
        g_main_context_invoke(ctx, tray_quit_on_loop, NULL);
        g_main_context_unref(ctx);
    }
    pthread_join(g_tray.thread, NULL);
    pthread_mutex_lock(&g_tray.mu);
    if (g_tray.evfd >= 0) {
        close(g_tray.evfd);
        g_tray.evfd = -1;
    }
    pthread_mutex_unlock(&g_tray.mu);
}

static void clean_mnemonic(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    size_t j = 0;
    for (size_t i = 0; src && src[i] && j + 1 < cap; i++) {
        if (src[i] == '_') {
            if (src[i + 1] == '_') { dst[j++] = '_'; i++; }
            continue;
        }
        dst[j++] = src[i];
    }
    dst[j] = '\0';
    size_t start = 0;
    while (dst[start] && (unsigned char)dst[start] <= ' ') start++;
    if (start > 0) memmove(dst, dst + start, j - start + 1);
    size_t len = strlen(dst);
    while (len > 0 && (unsigned char)dst[len - 1] <= ' ') {
        dst[--len] = '\0';
    }
}

static void tray_parse_menu_list(
    GVariant *children,
    int depth,
    TempMenuNode *nodes,
    int *count,
    int32_t *head,
    int32_t *tail
) {
    *head = -1;
    *tail = -1;
    if (!children || depth > MAX_MENU_DEPTH || *count >= MAX_MENU_TREE_NODES) return;
    if (!g_variant_is_of_type(children, G_VARIANT_TYPE("av"))) return;

    GVariantIter cit;
    GVariant *child_v = NULL;
    g_variant_iter_init(&cit, children);
    while (g_variant_iter_loop(&cit, "v", &child_v)) {
        if (!child_v || !g_variant_is_of_type(child_v, G_VARIANT_TYPE("(ia{sv}av)"))) continue;
        if (*count >= MAX_MENU_TREE_NODES) break;

        int32_t cid = 0;
        GVariant *cprops = NULL;
        GVariant *csub = NULL;
        g_variant_get(child_v, "(i@a{sv}@av)", &cid, &cprops, &csub);

        char lbl[MENU_LABEL_CAP] = {0};
        int enabled = 1, visible = 1, is_sep = 0, has_toggle = 0, checked = 0, is_radio = 0;
        if (cprops) {
            GVariantIter pit;
            gchar *pk = NULL;
            GVariant *pv = NULL;
            g_variant_iter_init(&pit, cprops);
            while (g_variant_iter_loop(&pit, "{sv}", &pk, &pv)) {
                if (!pk || !pv) continue;
                if (strcmp(pk, "label") == 0 && g_variant_is_of_type(pv, G_VARIANT_TYPE_STRING)) {
                    clean_mnemonic(lbl, sizeof(lbl), g_variant_get_string(pv, NULL));
                } else if (strcmp(pk, "enabled") == 0 && g_variant_is_of_type(pv, G_VARIANT_TYPE_BOOLEAN)) {
                    enabled = g_variant_get_boolean(pv) ? 1 : 0;
                } else if (strcmp(pk, "visible") == 0 && g_variant_is_of_type(pv, G_VARIANT_TYPE_BOOLEAN)) {
                    visible = g_variant_get_boolean(pv) ? 1 : 0;
                } else if (strcmp(pk, "type") == 0 && g_variant_is_of_type(pv, G_VARIANT_TYPE_STRING)) {
                    if (strcmp(g_variant_get_string(pv, NULL), "separator") == 0) is_sep = 1;
                } else if (strcmp(pk, "toggle-type") == 0 && g_variant_is_of_type(pv, G_VARIANT_TYPE_STRING)) {
                    const char *tt = g_variant_get_string(pv, NULL);
                    if (tt && tt[0]) {
                        has_toggle = 1;
                        if (strcmp(tt, "radio") == 0) is_radio = 1;
                    }
                } else if (strcmp(pk, "toggle-state") == 0 && g_variant_is_of_type(pv, G_VARIANT_TYPE_INT32)) {
                    checked = (g_variant_get_int32(pv) == 1) ? 1 : 0;
                }
            }
            g_variant_unref(cprops);
        }

        if (!visible) {
            if (csub) g_variant_unref(csub);
            continue;
        }

        int32_t idx = (*count)++;
        TempMenuNode *n = &nodes[idx];
        memset(n, 0, sizeof(*n));
        n->id = cid;
        copy_str(n->label, sizeof(n->label), lbl);
        n->enabled = enabled;
        n->is_sep = is_sep;
        n->has_toggle = has_toggle;
        n->checked = checked;
        n->is_radio = is_radio;
        n->first_child = -1;
        n->next_sibling = -1;

        if (csub) {
            int32_t chead = -1;
            int32_t ctail = -1;
            tray_parse_menu_list(csub, depth + 1, nodes, count, &chead, &ctail);
            n = &nodes[idx];
            n->first_child = chead;
            g_variant_unref(csub);
        }

        if (!is_sep && !n->label[0] && n->first_child < 0) {
            continue;
        }
        if (is_sep) {
            if (*head < 0) continue;
            if (*tail >= 0 && nodes[*tail].is_sep) continue;
            nodes[*tail].next_sibling = idx;
            *tail = idx;
            continue;
        }
        if (*head < 0) {
            *head = idx;
            *tail = idx;
        } else {
            nodes[*tail].next_sibling = idx;
            *tail = idx;
        }
    }

    // Strip trailing separators so a sibling menu never ends with an empty divider.
    if (*tail >= 0 && nodes[*tail].is_sep) {
        if (*head == *tail) {
            *head = -1;
            *tail = -1;
        } else {
            int32_t prev = *head;
            while (prev >= 0 && nodes[prev].next_sibling != *tail) {
                prev = nodes[prev].next_sibling;
            }
            if (prev >= 0) {
                nodes[prev].next_sibling = -1;
                *tail = prev;
            } else {
                *head = -1;
                *tail = -1;
            }
        }
    }
}

static void tray_flatten_menu_nodes(
    const TempMenuNode *nodes,
    int32_t idx,
    int32_t parent,
    SniMenuItem *out,
    int *out_count
) {
    while (idx >= 0 && *out_count < MAX_MENU_ITEMS) {
        const TempMenuNode *n = &nodes[idx];
        int32_t my_index = *out_count;
        SniMenuItem *mi = &out[my_index];
        memset(mi, 0, sizeof(*mi));
        mi->id = n->id;
        mi->parent = parent;
        copy_str(mi->label, sizeof(mi->label), n->label);
        mi->enabled = n->enabled;
        mi->is_sep = n->is_sep;
        mi->has_children = n->first_child >= 0;
        mi->has_toggle = n->has_toggle;
        mi->checked = n->checked;
        mi->is_radio = n->is_radio;
        (*out_count)++;
        if (n->first_child >= 0) {
            tray_flatten_menu_nodes(nodes, n->first_child, my_index, out, out_count);
        }
        idx = n->next_sibling;
    }
}

static int32_t tray_store_menu_result(GVariant *ret, uint32_t req_id) {
    if (!ret || !g_variant_is_of_type(ret, G_VARIANT_TYPE("(u(ia{sv}av))"))) return 0;
    GVariant *root = g_variant_get_child_value(ret, 1);
    GVariant *children = (root && g_variant_is_of_type(root, G_VARIANT_TYPE("(ia{sv}av)")))
        ? g_variant_get_child_value(root, 2)
        : NULL;

    TempMenuNode *nodes = NULL;
    SniMenuItem *flat = NULL;
    int32_t flat_count = 0;
    if (children) {
        nodes = (TempMenuNode *)calloc(MAX_MENU_TREE_NODES, sizeof(TempMenuNode));
        flat = (SniMenuItem *)calloc(MAX_MENU_ITEMS, sizeof(SniMenuItem));
        if (nodes && flat) {
            int ncount = 0;
            int32_t head = -1;
            int32_t tail = -1;
            tray_parse_menu_list(children, 0, nodes, &ncount, &head, &tail);
            int out_count = 0;
            if (head >= 0) {
                tray_flatten_menu_nodes(nodes, head, -1, flat, &out_count);
            }
            flat_count = out_count;
        }
        g_variant_unref(children);
    }
    if (nodes) free(nodes);
    if (root) g_variant_unref(root);

    pthread_mutex_lock(&g_tray.mu);
    if (req_id != 0 && req_id != g_tray.menu_req_seq) {
        pthread_mutex_unlock(&g_tray.mu);
        if (flat) free(flat);
        return -1;
    }
    g_tray.menu_count = flat_count;
    if (flat && flat_count > 0) {
        memcpy(g_tray.menu_items, flat, (size_t)flat_count * sizeof(SniMenuItem));
    }
    pthread_mutex_unlock(&g_tray.mu);
    if (flat) free(flat);
    return flat_count;
}

/* Fetch real com.canonical.dbusmenu items for tray app `index` synchronously (best-effort AboutToShow
 * followed by GetLayout with short timeouts).
 * Kept for non-UI callers; the live shell uses dms_tray_fetch_menu_async() off the UI thread. */
int32_t dms_tray_fetch_menu(int32_t index) {
    if (index < 0) return 0;
    char bus[192] = {0}, mpath[192] = {0};
    GDBusConnection *conn = NULL;

    pthread_mutex_lock(&g_tray.mu);
    g_tray.menu_count = 0;
    int cur = 0;
    for (int i = 0; i < MAX_TRAY_ITEMS; i++) {
        if (!g_tray.items[i].active) continue;
        if (cur == index) {
            copy_str(bus, sizeof(bus), g_tray.items[i].bus_name);
            copy_str(mpath, sizeof(mpath), g_tray.items[i].menu_path);
            break;
        }
        cur++;
    }
    if (g_tray.conn) conn = G_DBUS_CONNECTION(g_object_ref(g_tray.conn));
    pthread_mutex_unlock(&g_tray.mu);

    if (!conn || !bus[0] || !mpath[0]) {
        if (conn) g_object_unref(conn);
        return 0;
    }

    // Best-effort AboutToShow(0) so dynamic tray apps populate their menu before GetLayout.
    GError *about_err = NULL;
    GVariant *about_ret = g_dbus_connection_call_sync(
        conn, bus, mpath, "com.canonical.dbusmenu", "AboutToShow",
        g_variant_new("(i)", 0), G_VARIANT_TYPE("(b)"),
        G_DBUS_CALL_FLAGS_NONE, TRAY_MENU_ABOUT_TIMEOUT_MS, NULL, &about_err
    );
    if (about_err) g_error_free(about_err);
    if (about_ret) g_variant_unref(about_ret);

    const char *props_arr[] = {
        "label", "enabled", "visible", "type",
        "toggle-type", "toggle-state", "children-display", NULL
    };
    GVariant *params = g_variant_new("(ii^as)", 0, -1, props_arr);
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_sync(
        conn, bus, mpath, "com.canonical.dbusmenu", "GetLayout",
        params, G_VARIANT_TYPE("(u(ia{sv}av))"),
        G_DBUS_CALL_FLAGS_NONE, TRAY_MENU_LAYOUT_TIMEOUT_MS, NULL, &err
    );
    g_object_unref(conn);
    if (err || !ret) {
        if (err) g_error_free(err);
        return 0;
    }

    int count = tray_store_menu_result(ret, 0);
    g_variant_unref(ret);
    return count;
}

static void tray_finish_menu_fetch(uint32_t req_id, int32_t app_index, int32_t count) {
    pthread_mutex_lock(&g_tray.mu);
    int current = (req_id != 0 && req_id == g_tray.menu_req_seq);
    if (current) {
        if (count <= 0) g_tray.menu_count = 0;
        g_tray.menu_app_index = app_index;
        g_tray.menu_seq++;
    }
    pthread_mutex_unlock(&g_tray.mu);
    if (current) tray_signal_ui();
}

static void on_tray_menu_ready(GObject *src, GAsyncResult *res, gpointer user_data) {
    TrayMenuFetchArg *a = (TrayMenuFetchArg *)user_data;
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    int32_t count = 0;
    if (err) {
        g_error_free(err);
    } else if (ret) {
        count = tray_store_menu_result(ret, a ? a->req_id : 0);
        g_variant_unref(ret);
    }
    tray_finish_menu_fetch(a ? a->req_id : 0, a ? a->app_index : -1, count);
    free(a);
}

static void on_tray_about_to_show_ready(GObject *src, GAsyncResult *res, gpointer user_data) {
    TrayMenuFetchCall *call = (TrayMenuFetchCall *)user_data;
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (err) g_error_free(err);
    if (ret) g_variant_unref(ret);
    if (!call) return;
    TrayMenuFetchArg *a = call->arg;
    GDBusConnection *conn = call->conn;
    free(call);
    if (!a) {
        if (conn) g_object_unref(conn);
        return;
    }
    int stale = 0;
    pthread_mutex_lock(&g_tray.mu);
    if (a->req_id != g_tray.menu_req_seq || !g_tray.conn) stale = 1;
    pthread_mutex_unlock(&g_tray.mu);
    if (stale || !conn) {
        if (conn) g_object_unref(conn);
        free(a);
        return;
    }
    const char *props_arr[] = {
        "label", "enabled", "visible", "type",
        "toggle-type", "toggle-state", "children-display", NULL
    };
    GVariant *params = g_variant_new("(ii^as)", 0, -1, props_arr);
    g_dbus_connection_call(
        conn, a->bus_name, a->menu_path, "com.canonical.dbusmenu", "GetLayout",
        params, G_VARIANT_TYPE("(u(ia{sv}av))"),
        G_DBUS_CALL_FLAGS_NONE, TRAY_MENU_LAYOUT_TIMEOUT_MS, NULL, on_tray_menu_ready, a
    );
    g_object_unref(conn);
}

static gboolean tray_fetch_menu_on_loop(gpointer data) {
    TrayMenuFetchArg *a = (TrayMenuFetchArg *)data;
    if (!a) return G_SOURCE_REMOVE;
    GDBusConnection *conn = NULL;
    pthread_mutex_lock(&g_tray.mu);
    if (a->req_id != g_tray.menu_req_seq) {
        pthread_mutex_unlock(&g_tray.mu);
        free(a);
        return G_SOURCE_REMOVE;
    }
    if (g_tray.conn) conn = G_DBUS_CONNECTION(g_object_ref(g_tray.conn));
    pthread_mutex_unlock(&g_tray.mu);
    if (!conn || !a->bus_name[0] || !a->menu_path[0]) {
        if (conn) g_object_unref(conn);
        tray_finish_menu_fetch(a->req_id, a->app_index, 0);
        free(a);
        return G_SOURCE_REMOVE;
    }
    TrayMenuFetchCall *call = (TrayMenuFetchCall *)calloc(1, sizeof(TrayMenuFetchCall));
    if (!call) {
        g_object_unref(conn);
        tray_finish_menu_fetch(a->req_id, a->app_index, 0);
        free(a);
        return G_SOURCE_REMOVE;
    }
    call->arg = a;
    call->conn = conn; // transfer our ref to the call chain
    g_dbus_connection_call(
        conn, a->bus_name, a->menu_path, "com.canonical.dbusmenu", "AboutToShow",
        g_variant_new("(i)", 0), G_VARIANT_TYPE("(b)"),
        G_DBUS_CALL_FLAGS_NONE, TRAY_MENU_ABOUT_TIMEOUT_MS, NULL,
        on_tray_about_to_show_ready, call
    );
    return G_SOURCE_REMOVE;
}

/* Non-blocking menu fetch: runs AboutToShow then GetLayout asynchronously on the tray GMainContext and
 * bumps menu_seq (plus tray eventfd) when finished so the UI thread never blocks on D-Bus.
 * If the tray thread is still initializing its GMainContext, the latest request is queued
 * and dispatched as soon as the context becomes ready. */
int32_t dms_tray_fetch_menu_async(int32_t index) {
    if (index < 0) return 0;
    TrayMenuFetchArg *a = (TrayMenuFetchArg *)calloc(1, sizeof(TrayMenuFetchArg));
    if (!a) return 0;
    GMainContext *ctx = NULL;
    int queued = 0;

    pthread_mutex_lock(&g_tray.mu);
    if (tray_resolve_item_locked(
            index, a->bus_name, sizeof(a->bus_name), a->menu_path, sizeof(a->menu_path))) {
        a->app_index = index;
        if (g_tray.ctx && g_tray.conn) {
            a->req_id = ++g_tray.menu_req_seq;
            ctx = g_main_context_ref(g_tray.ctx);
        } else if (g_tray.started) {
            g_tray.pending_menu_valid = 1;
            g_tray.pending_menu_index = index;
            queued = 1;
        }
    }
    pthread_mutex_unlock(&g_tray.mu);

    if (queued) {
        free(a);
        return 1;
    }
    if (!ctx) {
        free(a);
        return 0;
    }
    g_main_context_invoke(ctx, tray_fetch_menu_on_loop, a);
    g_main_context_unref(ctx);
    return 1;
}

int32_t dms_tray_menu_count(void) {
    pthread_mutex_lock(&g_tray.mu);
    int c = g_tray.menu_count;
    pthread_mutex_unlock(&g_tray.mu);
    return c;
}

uint32_t dms_tray_menu_seq(void) {
    pthread_mutex_lock(&g_tray.mu);
    uint32_t s = g_tray.menu_seq;
    pthread_mutex_unlock(&g_tray.mu);
    return s;
}

int32_t dms_tray_menu_app_index(void) {
    pthread_mutex_lock(&g_tray.mu);
    int32_t i = g_tray.menu_app_index;
    pthread_mutex_unlock(&g_tray.mu);
    return i;
}

int32_t dms_tray_menu_item_id(int32_t row) {
    pthread_mutex_lock(&g_tray.mu);
    int32_t id = (row >= 0 && row < g_tray.menu_count) ? g_tray.menu_items[row].id : 0;
    pthread_mutex_unlock(&g_tray.mu);
    return id;
}

int32_t dms_tray_menu_item_parent(int32_t row) {
    pthread_mutex_lock(&g_tray.mu);
    int32_t parent = (row >= 0 && row < g_tray.menu_count) ? g_tray.menu_items[row].parent : -1;
    pthread_mutex_unlock(&g_tray.mu);
    return parent;
}

int32_t dms_tray_menu_item_flags(int32_t row) {
    pthread_mutex_lock(&g_tray.mu);
    int32_t f = 0;
    if (row >= 0 && row < g_tray.menu_count) {
        const SniMenuItem *mi = &g_tray.menu_items[row];
        if (mi->enabled) f |= 1;
        if (mi->is_sep) f |= 2;
        if (mi->has_children) f |= 4;
        if (mi->has_toggle) f |= 8;
        if (mi->checked) f |= 16;
        if (mi->is_radio) f |= 32;
    }
    pthread_mutex_unlock(&g_tray.mu);
    return f;
}

int32_t dms_tray_menu_item_label(int32_t row, uint8_t *out, size_t out_cap) {
    if (!out || out_cap == 0) return 0;
    pthread_mutex_lock(&g_tray.mu);
    size_t n = 0;
    if (row >= 0 && row < g_tray.menu_count) {
        const char *s = g_tray.menu_items[row].label;
        n = strlen(s);
        if (n > out_cap) n = out_cap;
        if (n > 0) memcpy(out, s, n);
    }
    pthread_mutex_unlock(&g_tray.mu);
    return (int32_t)n;
}

typedef struct {
    char bus_name[192];
    char menu_path[192];
    int32_t item_id;
} TrayMenuClickArg;

static gboolean tray_menu_click_on_loop(gpointer data) {
    TrayMenuClickArg *a = (TrayMenuClickArg *)data;
    if (g_tray.conn && a) {
        g_dbus_connection_call(
            g_tray.conn, a->bus_name, a->menu_path, "com.canonical.dbusmenu", "Event",
            g_variant_new("(isvu)", a->item_id, "clicked", g_variant_new_string(""), (uint32_t)0),
            NULL, G_DBUS_CALL_FLAGS_NONE, 1500, NULL, NULL, NULL
        );
    }
    return G_SOURCE_REMOVE;
}

void dms_tray_menu_click(int32_t app_index, int32_t item_id) {
    if (app_index < 0) return;
    pthread_mutex_lock(&g_tray.mu);
    GMainContext *ctx = g_tray.ctx ? g_main_context_ref(g_tray.ctx) : NULL;
    TrayMenuClickArg *a = NULL;
    int cur = 0;
    for (int i = 0; i < MAX_TRAY_ITEMS; i++) {
        if (!g_tray.items[i].active) continue;
        if (cur == app_index) {
            if (g_tray.items[i].menu_path[0]) {
                a = (TrayMenuClickArg *)calloc(1, sizeof(TrayMenuClickArg));
                if (a) {
                    copy_str(a->bus_name, sizeof(a->bus_name), g_tray.items[i].bus_name);
                    copy_str(a->menu_path, sizeof(a->menu_path), g_tray.items[i].menu_path);
                    a->item_id = item_id;
                }
            }
            break;
        }
        cur++;
    }
    pthread_mutex_unlock(&g_tray.mu);
    if (ctx && a) {
        g_main_context_invoke_full(ctx, G_PRIORITY_DEFAULT, tray_menu_click_on_loop, a, free);
    } else if (a) {
        free(a);
    }
    if (ctx) g_main_context_unref(ctx);
}

/* Native zero-subprocess, non-blocking backlight control via systemd-logind D-Bus! */
static GDBusConnection *g_sys_bus = NULL;
static gint64 g_brightness_dbus_retry_after_us = 0;
static pthread_mutex_t g_sys_bus_mu = PTHREAD_MUTEX_INITIALIZER;

#define BRIGHTNESS_DBUS_BACKOFF_US (30LL * G_USEC_PER_SEC)

typedef struct {
    char dev[128];
    uint32_t raw_val;
} BrightnessReq;

static void brightness_run_fallback(const char *dev, uint32_t raw_val) {
    if (!dev || !dev[0] || strchr(dev, '/') != NULL || strstr(dev, "..") != NULL) return;
    /* 1. Direct sysfs write if the user has video-group write permissions. */
    char sysfs_path[256];
    int pn = snprintf(sysfs_path, sizeof(sysfs_path), "/sys/class/backlight/%s/brightness", dev);
    if (pn > 0 && (size_t)pn < sizeof(sysfs_path)) {
        int fd = open(sysfs_path, O_WRONLY | O_CLOEXEC);
        if (fd >= 0) {
            char val_buf[32];
            int vn = snprintf(val_buf, sizeof(val_buf), "%u", raw_val);
            int wrote = 0;
            if (vn > 0 && (size_t)vn < sizeof(val_buf)) {
                ssize_t w;
                do {
                    w = write(fd, val_buf, (size_t)vn);
                } while (w < 0 && errno == EINTR);
                wrote = (w == (ssize_t)vn);
            }
            close(fd);
            if (wrote) return;
        }
    }
    /* 2. Detached brightnessctl fallback so even the first failed D-Bus call takes effect. */
    char val_str[32];
    snprintf(val_str, sizeof(val_str), "%u", raw_val);
    gchar *argv[] = { (gchar *)"brightnessctl", (gchar *)"-d", (gchar *)dev, (gchar *)"set", (gchar *)val_str, NULL };
    g_spawn_async(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, NULL, NULL);
}

static void on_set_brightness_done(GObject *src, GAsyncResult *res, gpointer user_data) {
    BrightnessReq *br = (BrightnessReq *)user_data;
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (err) {
        pthread_mutex_lock(&g_sys_bus_mu);
        g_brightness_dbus_retry_after_us = g_get_monotonic_time() + BRIGHTNESS_DBUS_BACKOFF_US;
        pthread_mutex_unlock(&g_sys_bus_mu);
        g_error_free(err);
        if (br) brightness_run_fallback(br->dev, br->raw_val);
    } else {
        pthread_mutex_lock(&g_sys_bus_mu);
        g_brightness_dbus_retry_after_us = 0;
        pthread_mutex_unlock(&g_sys_bus_mu);
    }
    if (ret) g_variant_unref(ret);
    free(br);
}

static gboolean set_brightness_on_loop(gpointer data) {
    BrightnessReq *br = (BrightnessReq *)data;
    if (!br) return G_SOURCE_REMOVE;
    pthread_mutex_lock(&g_sys_bus_mu);
    if (g_sys_bus && g_dbus_connection_is_closed(g_sys_bus)) {
        g_object_unref(g_sys_bus);
        g_sys_bus = NULL;
    }
    GDBusConnection *bus = g_sys_bus ? G_DBUS_CONNECTION(g_object_ref(g_sys_bus)) : NULL;
    int backoff_active = (g_brightness_dbus_retry_after_us > 0
                          && g_get_monotonic_time() < g_brightness_dbus_retry_after_us);
    if (backoff_active && bus) {
        g_object_unref(bus);
        bus = NULL;
    }
    int need_connect = (!bus && !backoff_active);
    pthread_mutex_unlock(&g_sys_bus_mu);

    /* Never hold g_sys_bus_mu across synchronous D-Bus connect: UI callers read the backoff under it. */
    if (need_connect) {
        GError *berr = NULL;
        GDBusConnection *newbus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &berr);
        if (berr) g_error_free(berr);
        if (newbus) {
            pthread_mutex_lock(&g_sys_bus_mu);
            if (!g_sys_bus) {
                g_sys_bus = newbus;
                bus = G_DBUS_CONNECTION(g_object_ref(g_sys_bus));
            } else {
                bus = G_DBUS_CONNECTION(g_object_ref(g_sys_bus));
                g_object_unref(newbus);
            }
            g_brightness_dbus_retry_after_us = 0;
            pthread_mutex_unlock(&g_sys_bus_mu);
        } else {
            pthread_mutex_lock(&g_sys_bus_mu);
            g_brightness_dbus_retry_after_us = g_get_monotonic_time() + BRIGHTNESS_DBUS_BACKOFF_US;
            pthread_mutex_unlock(&g_sys_bus_mu);
        }
    }

    if (bus) {
        BrightnessReq *cb_req = (BrightnessReq *)calloc(1, sizeof(BrightnessReq));
        if (cb_req) {
            memcpy(cb_req, br, sizeof(BrightnessReq));
        }
        g_dbus_connection_call(
            bus,
            "org.freedesktop.login1",
            "/org/freedesktop/login1/session/auto",
            "org.freedesktop.login1.Session",
            "SetBrightness",
            g_variant_new("(ssu)", "backlight", br->dev, br->raw_val),
            NULL,
            G_DBUS_CALL_FLAGS_NONE,
            500,
            NULL,
            on_set_brightness_done,
            cb_req
        );
        g_object_unref(bus);
    } else {
        brightness_run_fallback(br->dev, br->raw_val);
    }
    return G_SOURCE_REMOVE;
}

int32_t dms_sys_set_brightness(const uint8_t *dev_bytes, size_t dev_len, uint32_t raw_val) {
    if (!dev_bytes || dev_len == 0 || dev_len >= 128) return 0;

    pthread_mutex_lock(&g_sys_bus_mu);
    gint64 retry_after = g_brightness_dbus_retry_after_us;
    pthread_mutex_unlock(&g_sys_bus_mu);
    if (retry_after > 0 && g_get_monotonic_time() < retry_after) return 0;

    pthread_mutex_lock(&g_tray.mu);
    GMainContext *ctx = g_tray.ctx ? g_main_context_ref(g_tray.ctx) : NULL;
    pthread_mutex_unlock(&g_tray.mu);
    /* No tray loop to dispatch the async logind reply: let the Blood layer use its sysfs/brightnessctl fallback. */
    if (!ctx) return 0;

    BrightnessReq *br = (BrightnessReq *)calloc(1, sizeof(BrightnessReq));
    if (!br) {
        g_main_context_unref(ctx);
        return 0;
    }
    memcpy(br->dev, dev_bytes, dev_len);
    br->dev[dev_len] = '\0';
    br->raw_val = raw_val;

    g_main_context_invoke_full(ctx, G_PRIORITY_DEFAULT, set_brightness_on_loop, br, free);
    g_main_context_unref(ctx);
    return 1;
}
