#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <time.h>
#include <sys/mman.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "xdg-shell-client-protocol.h"
#include "wlr-layer-shell-client-protocol.h"
#include "ext-session-lock-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"

#define MAX_SLOTS 24
#define MAX_SHM_BUFS 3
#define MAX_OUTPUTS 8
#define EVENT_CAP 1024

/* Event kinds:
 * 1 = Configure (a=w, b=h)
 * 2 = Close
 * 3 = PointerMotion (a=x, b=y)
 * 4 = PointerButton (a=x, b=y, c=pressed, u0=button)
 * 5 = PointerScroll (a=delta, b=axis)
 * 6 = KeyPress (a=utf8_len, b=mod_mask, c=is_repeat, u0=keysym, u1=utf8_packed)
 * 7 = FrameDone
 * 8 = PointerLeave
 * 9 = LockState (a=1 locked, a=0 finished/unlocked)
 */
typedef struct {
    int32_t kind;
    int32_t slot;
    int32_t a;
    int32_t b;
    int32_t c;
    uint32_t u0;
    uint32_t u1;
} WlQueuedEvent;

typedef struct {
    struct wl_buffer *buf;
    void *mem;
    size_t bytes;
    uint32_t width;
    uint32_t height;
    int busy;
} ShmBuf;

typedef struct {
    struct wl_output *output;
    uint32_t name;
    int32_t width;
    int32_t height;
    int32_t scale;
    int active;
} WlOutputInfo;

typedef struct {
    int active;
    int is_layer;
    int is_lock;
    uint32_t lock_output_name;
    struct wl_surface *wl_surf;
    struct xdg_surface *xdg_surf;
    struct xdg_toplevel *xdg_top;
    struct zwlr_layer_surface_v1 *layer_surf;
    struct ext_session_lock_surface_v1 *lock_surf;
    struct wp_viewport *viewport;
    struct wp_fractional_scale_v1 *frac_scale;
    struct wl_callback *frame_cb;
    uint32_t width;
    uint32_t height;
    int32_t buffer_scale;
    uint32_t scale_120;
    int configured;
    uint32_t pending_lock_serial;
    int has_pending_lock_serial;
    int frame_pending;
    ShmBuf shm_bufs[MAX_SHM_BUFS];
} WlSlot;

typedef struct {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    uint32_t compositor_ver;
    struct wl_shm *shm;
    struct xdg_wm_base *wm_base;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct ext_session_lock_manager_v1 *lock_mgr;
    struct wp_viewporter *viewporter;
    struct wp_fractional_scale_manager_v1 *frac_mgr;
    struct zwp_virtual_keyboard_manager_v1 *vk_mgr;
    struct wp_cursor_shape_manager_v1 *cursor_mgr;
    struct wp_cursor_shape_device_v1 *cursor_dev;
    struct ext_session_lock_v1 *session_lock;
    int session_locked;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct wl_keyboard *keyboard;

    WlOutputInfo outputs[MAX_OUTPUTS];

    struct xkb_context *xkb_ctx;
    struct xkb_keymap *xkb_keymap;
    struct xkb_state *xkb_state;
    uint32_t mod_mask;

    /* Key repeat state */
    int32_t repeat_rate;
    int32_t repeat_delay;
    int repeat_active;
    int repeat_slot;
    uint32_t repeat_key;
    uint32_t repeat_sym;
    int32_t repeat_utf8_len;
    uint32_t repeat_utf8_packed;
    int64_t repeat_next_ms;

    WlSlot slots[MAX_SLOTS];
    int pointer_slot;
    int keyboard_slot;
    int32_t pointer_x;
    int32_t pointer_y;
    uint32_t pointer_enter_serial;
    int32_t cursor_shape;
    int axis_value120_seen;

    WlQueuedEvent events[EVENT_CAP];
    int ev_head;
    int ev_tail;
    int connected;
} WlCtx;

/* Minimal cursor-shape-v1 client bindings (matches wayland-scanner output; zero extra shared-library deps). */
struct wp_cursor_shape_manager_v1;
struct wp_cursor_shape_device_v1;

static const struct wl_interface wp_cursor_shape_device_v1_iface;
static const struct wl_interface *cursor_shape_types[] = {
    NULL,
    NULL,
    &wp_cursor_shape_device_v1_iface,
    &wl_pointer_interface,
    &wp_cursor_shape_device_v1_iface,
    NULL,
};
static const struct wl_message cursor_shape_mgr_requests[] = {
    { "destroy", "", cursor_shape_types + 0 },
    { "get_pointer", "no", cursor_shape_types + 2 },
    { "get_tablet_tool_v2", "no", cursor_shape_types + 4 },
};
static const struct wl_interface wp_cursor_shape_manager_v1_iface = {
    "wp_cursor_shape_manager_v1", 1,
    3, cursor_shape_mgr_requests,
    0, NULL,
};
static const struct wl_message cursor_shape_dev_requests[] = {
    { "destroy", "", cursor_shape_types + 0 },
    { "set_shape", "uu", cursor_shape_types + 0 },
};
static const struct wl_interface wp_cursor_shape_device_v1_iface = {
    "wp_cursor_shape_device_v1", 1,
    2, cursor_shape_dev_requests,
    0, NULL,
};

static WlCtx g_wl = {0};

static void ensure_cursor_shape_dev(void) {
    if (g_wl.cursor_mgr && g_wl.pointer && !g_wl.cursor_dev) {
        g_wl.cursor_dev = (struct wp_cursor_shape_device_v1 *)wl_proxy_marshal_flags(
            (struct wl_proxy *)g_wl.cursor_mgr, 1,
            &wp_cursor_shape_device_v1_iface,
            wl_proxy_get_version((struct wl_proxy *)g_wl.cursor_mgr),
            0, NULL, g_wl.pointer);
    }
}

static int create_lock_surface_for_output(int out_idx);
void dms_wl_close_slot(int32_t slot);

static int64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void push_ev(int32_t kind, int32_t slot, int32_t a, int32_t b, int32_t c, uint32_t u0, uint32_t u1) {
    /* Coalesce consecutive PointerMotion events for the same slot. */
    if (kind == 3 && g_wl.ev_head != g_wl.ev_tail) {
        int last = (g_wl.ev_tail + EVENT_CAP - 1) % EVENT_CAP;
        if (g_wl.events[last].kind == 3 && g_wl.events[last].slot == slot) {
            g_wl.events[last].a = a;
            g_wl.events[last].b = b;
            return;
        }
    }
    /* Coalesce consecutive FrameDone events for the same slot. */
    if (kind == 7 && g_wl.ev_head != g_wl.ev_tail) {
        int last = (g_wl.ev_tail + EVENT_CAP - 1) % EVENT_CAP;
        if (g_wl.events[last].kind == 7 && g_wl.events[last].slot == slot) {
            return;
        }
    }

    int next = (g_wl.ev_tail + 1) % EVENT_CAP;
    if (next == g_wl.ev_head) {
        /* Never evict critical events for an expendable motion/frame event. */
        if (kind == 3 || kind == 7) return;
        /* Try to evict the oldest expendable event (PointerMotion or FrameDone) before dropping anything critical. */
        int found = -1;
        int idx = g_wl.ev_head;
        while (idx != g_wl.ev_tail) {
            int k = g_wl.events[idx].kind;
            if (k == 3 || k == 7) {
                found = idx;
                break;
            }
            idx = (idx + 1) % EVENT_CAP;
        }
        if (found >= 0) {
            int cur = found;
            while (1) {
                int nx = (cur + 1) % EVENT_CAP;
                if (nx == g_wl.ev_tail) break;
                g_wl.events[cur] = g_wl.events[nx];
                cur = nx;
            }
            g_wl.ev_tail = cur;
            next = (g_wl.ev_tail + 1) % EVENT_CAP;
        } else {
            g_wl.ev_head = (g_wl.ev_head + 1) % EVENT_CAP;
        }
    }
    g_wl.events[g_wl.ev_tail] = (WlQueuedEvent){ kind, slot, a, b, c, u0, u1 };
    g_wl.ev_tail = next;
}

static void purge_slot_events(int32_t slot) {
    if (g_wl.ev_head == g_wl.ev_tail) return;
    int write = g_wl.ev_head;
    int read = g_wl.ev_head;
    while (read != g_wl.ev_tail) {
        if (g_wl.events[read].slot != slot) {
            if (write != read) g_wl.events[write] = g_wl.events[read];
            write = (write + 1) % EVENT_CAP;
        }
        read = (read + 1) % EVENT_CAP;
    }
    g_wl.ev_tail = write;
}

static int find_slot_by_surf(struct wl_surface *s) {
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (g_wl.slots[i].active && g_wl.slots[i].wl_surf == s) return i;
    }
    return -1;
}

static int alloc_slot(void) {
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (!g_wl.slots[i].active) return i;
    }
    return -1;
}

static void output_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph,
                            int32_t sub, const char *make, const char *model, int32_t tr) {
    (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sub; (void)make; (void)model; (void)tr;
}
static void output_mode(void *d, struct wl_output *o, uint32_t flags, int32_t w, int32_t h, int32_t refresh) {
    (void)o; (void)refresh;
    WlOutputInfo *info = (WlOutputInfo *)d;
    if (info && (flags & WL_OUTPUT_MODE_CURRENT)) {
        info->width = w;
        info->height = h;
    }
}
static void output_done(void *d, struct wl_output *o) { (void)d; (void)o; }
static void output_scale(void *d, struct wl_output *o, int32_t factor) {
    (void)o;
    WlOutputInfo *info = (WlOutputInfo *)d;
    if (info && factor > 0 && factor <= 4) info->scale = factor;
}
static void output_name(void *d, struct wl_output *o, const char *name) { (void)d; (void)o; (void)name; }
static void output_desc(void *d, struct wl_output *o, const char *desc) { (void)d; (void)o; (void)desc; }

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
    .name = output_name,
    .description = output_desc,
};

static void wm_base_ping(void *data, struct xdg_wm_base *base, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(base, serial);
}
static const struct xdg_wm_base_listener wm_base_listener = { .ping = wm_base_ping };

static void pointer_enter(void *d, struct wl_pointer *p, uint32_t ser, struct wl_surface *s, wl_fixed_t sx, wl_fixed_t sy) {
    (void)d; (void)p;
    g_wl.pointer_enter_serial = ser;
    g_wl.cursor_shape = 0;
    g_wl.pointer_slot = find_slot_by_surf(s);
    g_wl.pointer_x = wl_fixed_to_int(sx);
    g_wl.pointer_y = wl_fixed_to_int(sy);
    if (g_wl.pointer_slot >= 0) push_ev(3, g_wl.pointer_slot, g_wl.pointer_x, g_wl.pointer_y, 0, 0, 0);
}
static void pointer_leave(void *d, struct wl_pointer *p, uint32_t ser, struct wl_surface *s) {
    (void)d; (void)p; (void)ser; (void)s;
    int prev = g_wl.pointer_slot;
    g_wl.pointer_slot = -1;
    g_wl.cursor_shape = 0;
    if (prev >= 0) push_ev(8, prev, 0, 0, 0, 0, 0);
}
static void pointer_motion(void *d, struct wl_pointer *p, uint32_t time, wl_fixed_t sx, wl_fixed_t sy) {
    (void)d; (void)p; (void)time;
    g_wl.pointer_x = wl_fixed_to_int(sx);
    g_wl.pointer_y = wl_fixed_to_int(sy);
    if (g_wl.pointer_slot >= 0) push_ev(3, g_wl.pointer_slot, g_wl.pointer_x, g_wl.pointer_y, 0, 0, 0);
}
static void pointer_button(void *d, struct wl_pointer *p, uint32_t ser, uint32_t time, uint32_t btn, uint32_t st) {
    (void)d; (void)p; (void)ser; (void)time;
    if (g_wl.pointer_slot >= 0) {
        push_ev(4, g_wl.pointer_slot, g_wl.pointer_x, g_wl.pointer_y, (int32_t)st, btn, 0);
    }
}
static void pointer_axis(void *d, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t val) {
    (void)d; (void)p; (void)time;
    if (g_wl.pointer_slot >= 0 && !g_wl.axis_value120_seen) {
        int32_t v = (int32_t)wl_fixed_to_double(val);
        if (v == 0 && val != 0) v = val > 0 ? 1 : -1;
        push_ev(5, g_wl.pointer_slot, v, (int32_t)axis, 0, 0, 0);
    }
}
static void pointer_frame(void *d, struct wl_pointer *p) {
    (void)d; (void)p;
    g_wl.axis_value120_seen = 0;
}
static void pointer_axis_source(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void pointer_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void pointer_axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t dsc) { (void)d; (void)p; (void)a; (void)dsc; }
static void pointer_axis_value120(void *d, struct wl_pointer *p, uint32_t a, int32_t v) {
    (void)d; (void)p;
    g_wl.axis_value120_seen = 1;
    if (g_wl.pointer_slot >= 0 && v != 0) {
        int32_t steps = v / 120;
        if (steps == 0) steps = v > 0 ? 1 : -1;
        push_ev(5, g_wl.pointer_slot, steps * 15, (int32_t)a, 0, 0, 0);
    }
}
static void pointer_axis_rel_dir(void *d, struct wl_pointer *p, uint32_t a, uint32_t dir) { (void)d; (void)p; (void)a; (void)dir; }

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter,
    .leave = pointer_leave,
    .motion = pointer_motion,
    .button = pointer_button,
    .axis = pointer_axis,
    .frame = pointer_frame,
    .axis_source = pointer_axis_source,
    .axis_stop = pointer_axis_stop,
    .axis_discrete = pointer_axis_discrete,
    .axis_value120 = pointer_axis_value120,
    .axis_relative_direction = pointer_axis_rel_dir,
};

static void kb_keymap(void *d, struct wl_keyboard *kb, uint32_t fmt, int32_t fd, uint32_t sz) {
    (void)d; (void)kb;
    if (fmt != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) { close(fd); return; }
    char *map_str = mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map_str == MAP_FAILED) return;
    if (!g_wl.xkb_ctx) g_wl.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (g_wl.xkb_keymap) xkb_keymap_unref(g_wl.xkb_keymap);
    if (g_wl.xkb_state) xkb_state_unref(g_wl.xkb_state);
    g_wl.xkb_keymap = xkb_keymap_new_from_string(g_wl.xkb_ctx, map_str, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map_str, sz);
    if (g_wl.xkb_keymap) g_wl.xkb_state = xkb_state_new(g_wl.xkb_keymap);
}
static void kb_enter(void *d, struct wl_keyboard *kb, uint32_t ser, struct wl_surface *s, struct wl_array *keys) {
    (void)d; (void)kb; (void)ser; (void)keys;
    g_wl.keyboard_slot = find_slot_by_surf(s);
    g_wl.repeat_active = 0;
}
static void kb_leave(void *d, struct wl_keyboard *kb, uint32_t ser, struct wl_surface *s) {
    (void)d; (void)kb; (void)ser; (void)s;
    g_wl.keyboard_slot = -1;
    g_wl.repeat_active = 0;
}
static void kb_key(void *d, struct wl_keyboard *kb, uint32_t ser, uint32_t time, uint32_t key, uint32_t state) {
    (void)d; (void)kb; (void)ser; (void)time;
    if (state == WL_KEYBOARD_KEY_STATE_RELEASED) {
        if (g_wl.repeat_active && g_wl.repeat_key == key) {
            g_wl.repeat_active = 0;
        }
        return;
    }
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED || g_wl.keyboard_slot < 0) return;
    uint32_t sym = 0;
    uint32_t utf8_packed = 0;
    int32_t utf8_len = 0;
    int repeats = 0;
    if (g_wl.xkb_state) {
        sym = (uint32_t)xkb_state_key_get_one_sym(g_wl.xkb_state, key + 8);
        char buf[8] = {0};
        int n = xkb_state_key_get_utf8(g_wl.xkb_state, key + 8, buf, sizeof(buf));
        if (n > 0 && n <= 4 && !(g_wl.mod_mask & 0x0Eu)) {
            if (!(n == 1 && ((uint8_t)buf[0] < 0x20u || (uint8_t)buf[0] == 0x7Fu))) {
                utf8_len = n;
                for (int i = 0; i < n; i++) {
                    utf8_packed |= ((uint32_t)(uint8_t)buf[i]) << (i * 8);
                }
            }
        }
        if (g_wl.xkb_keymap && g_wl.repeat_rate > 0) {
            repeats = xkb_keymap_key_repeats(g_wl.xkb_keymap, key + 8);
        }
    }
    push_ev(6, g_wl.keyboard_slot, utf8_len, (int32_t)g_wl.mod_mask, 0, sym, utf8_packed);
    if (repeats) {
        g_wl.repeat_active = 1;
        g_wl.repeat_slot = g_wl.keyboard_slot;
        g_wl.repeat_key = key;
        g_wl.repeat_sym = sym;
        g_wl.repeat_utf8_len = utf8_len;
        g_wl.repeat_utf8_packed = utf8_packed;
        int32_t delay = g_wl.repeat_delay > 0 ? g_wl.repeat_delay : 400;
        g_wl.repeat_next_ms = monotonic_ms() + delay;
    } else {
        g_wl.repeat_active = 0;
    }
}
static void kb_modifiers(void *d, struct wl_keyboard *kb, uint32_t ser, uint32_t dep, uint32_t lat, uint32_t lck, uint32_t grp) {
    (void)d; (void)kb; (void)ser;
    if (g_wl.xkb_state) {
        xkb_state_update_mask(g_wl.xkb_state, dep, lat, lck, 0, 0, grp);
        uint32_t m = 0;
        if (xkb_state_mod_name_is_active(g_wl.xkb_state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0) m |= 1u;
        if (xkb_state_mod_name_is_active(g_wl.xkb_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0) m |= 2u;
        if (xkb_state_mod_name_is_active(g_wl.xkb_state, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0) m |= 4u;
        if (xkb_state_mod_name_is_active(g_wl.xkb_state, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0) m |= 8u;
        g_wl.mod_mask = m;
    }
}
static void kb_repeat(void *d, struct wl_keyboard *kb, int32_t rate, int32_t delay) {
    (void)d; (void)kb;
    g_wl.repeat_rate = rate;
    g_wl.repeat_delay = delay;
}

static const struct wl_keyboard_listener kb_listener = {
    .keymap = kb_keymap,
    .enter = kb_enter,
    .leave = kb_leave,
    .key = kb_key,
    .modifiers = kb_modifiers,
    .repeat_info = kb_repeat,
};

static void seat_caps(void *d, struct wl_seat *seat, uint32_t caps) {
    (void)d;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !g_wl.pointer) {
        g_wl.pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(g_wl.pointer, &pointer_listener, NULL);
        ensure_cursor_shape_dev();
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && g_wl.pointer) {
        if (g_wl.cursor_dev) {
            wl_proxy_marshal_flags((struct wl_proxy *)g_wl.cursor_dev, 0, NULL,
                wl_proxy_get_version((struct wl_proxy *)g_wl.cursor_dev), WL_MARSHAL_FLAG_DESTROY);
            g_wl.cursor_dev = NULL;
        }
        wl_pointer_destroy(g_wl.pointer);
        g_wl.pointer = NULL;
        g_wl.pointer_slot = -1;
        g_wl.cursor_shape = 0;
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !g_wl.keyboard) {
        g_wl.keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(g_wl.keyboard, &kb_listener, NULL);
    }
}
static void seat_name(void *d, struct wl_seat *seat, const char *name) { (void)d; (void)seat; (void)name; }
static const struct wl_seat_listener seat_listener = { .capabilities = seat_caps, .name = seat_name };

static void reg_global(void *d, struct wl_registry *reg, uint32_t id, const char *iface, uint32_t ver) {
    (void)d;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        uint32_t bind_ver = ver < 4 ? ver : 4;
        g_wl.compositor = wl_registry_bind(reg, id, &wl_compositor_interface, bind_ver);
        g_wl.compositor_ver = bind_ver;
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        g_wl.shm = wl_registry_bind(reg, id, &wl_shm_interface, 1);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        g_wl.wm_base = wl_registry_bind(reg, id, &xdg_wm_base_interface, ver < 2 ? ver : 2);
        xdg_wm_base_add_listener(g_wl.wm_base, &wm_base_listener, NULL);
    } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
        g_wl.layer_shell = wl_registry_bind(reg, id, &zwlr_layer_shell_v1_interface, ver < 4 ? ver : 4);
    } else if (strcmp(iface, ext_session_lock_manager_v1_interface.name) == 0) {
        g_wl.lock_mgr = wl_registry_bind(reg, id, &ext_session_lock_manager_v1_interface, 1);
    } else if (strcmp(iface, wp_viewporter_interface.name) == 0) {
        g_wl.viewporter = wl_registry_bind(reg, id, &wp_viewporter_interface, 1);
    } else if (strcmp(iface, wp_fractional_scale_manager_v1_interface.name) == 0) {
        g_wl.frac_mgr = wl_registry_bind(reg, id, &wp_fractional_scale_manager_v1_interface, 1);
    } else if (strcmp(iface, zwp_virtual_keyboard_manager_v1_interface.name) == 0) {
        g_wl.vk_mgr = wl_registry_bind(reg, id, &zwp_virtual_keyboard_manager_v1_interface, 1);
    } else if (strcmp(iface, wp_cursor_shape_manager_v1_iface.name) == 0 && !g_wl.cursor_mgr) {
        g_wl.cursor_mgr = wl_registry_bind(reg, id, &wp_cursor_shape_manager_v1_iface, 1);
        ensure_cursor_shape_dev();
    } else if (strcmp(iface, wl_seat_interface.name) == 0 && !g_wl.seat) {
        uint32_t sver = ver < 8 ? ver : 8;
        g_wl.seat = wl_registry_bind(reg, id, &wl_seat_interface, sver);
        wl_seat_add_listener(g_wl.seat, &seat_listener, NULL);
    } else if (strcmp(iface, wl_output_interface.name) == 0) {
        for (int i = 0; i < MAX_OUTPUTS; i++) {
            if (!g_wl.outputs[i].active) {
                uint32_t over = ver < 4 ? ver : 4;
                g_wl.outputs[i].active = 1;
                g_wl.outputs[i].name = id;
                g_wl.outputs[i].scale = 1;
                g_wl.outputs[i].output = wl_registry_bind(reg, id, &wl_output_interface, over);
                wl_output_add_listener(g_wl.outputs[i].output, &output_listener, &g_wl.outputs[i]);
                /* Hotplug during active session lock: immediately attach a lock surface to the new output! */
                if (g_wl.session_lock) {
                    create_lock_surface_for_output(i);
                    wl_display_flush(g_wl.display);
                }
                break;
            }
        }
    }
}
static void reg_remove(void *d, struct wl_registry *reg, uint32_t id) {
    (void)d; (void)reg;
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (g_wl.slots[i].active && g_wl.slots[i].is_lock && g_wl.slots[i].lock_output_name == id) {
            dms_wl_close_slot(i);
        }
    }
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (g_wl.outputs[i].active && g_wl.outputs[i].name == id) {
            if (g_wl.outputs[i].output) wl_output_destroy(g_wl.outputs[i].output);
            memset(&g_wl.outputs[i], 0, sizeof(g_wl.outputs[i]));
            break;
        }
    }
}
static const struct wl_registry_listener reg_listener = { .global = reg_global, .global_remove = reg_remove };

int32_t dms_wl_connect(void) {
    /* Never let a closed IPC/Niri/child socket kill the shell or greeter with SIGPIPE! */
    signal(SIGPIPE, SIG_IGN);
    if (g_wl.connected) return 1;
    memset(&g_wl, 0, sizeof(g_wl));
    g_wl.pointer_slot = -1;
    g_wl.keyboard_slot = -1;
    g_wl.repeat_rate = 25;
    g_wl.repeat_delay = 400;
    g_wl.display = wl_display_connect(NULL);
    if (!g_wl.display) return 0;
    g_wl.registry = wl_display_get_registry(g_wl.display);
    wl_registry_add_listener(g_wl.registry, &reg_listener, NULL);
    wl_display_roundtrip(g_wl.display);
    wl_display_roundtrip(g_wl.display);
    if (!g_wl.compositor || !g_wl.shm) {
        wl_display_disconnect(g_wl.display);
        g_wl.display = NULL;
        return 0;
    }
    g_wl.connected = 1;
    return 1;
}

int32_t dms_wl_has_layer_shell(void) {
    return (g_wl.connected && g_wl.layer_shell != NULL) ? 1 : 0;
}

int32_t dms_wl_has_session_lock(void) {
    return (g_wl.connected && g_wl.lock_mgr != NULL) ? 1 : 0;
}

int32_t dms_wl_has_viewporter(void) {
    return (g_wl.connected && g_wl.viewporter != NULL) ? 1 : 0;
}

static void frac_preferred_scale(void *data, struct wp_fractional_scale_v1 *fs, uint32_t scale) {
    (void)fs;
    int slot = (int)(intptr_t)data;
    if (slot >= 0 && slot < MAX_SLOTS && g_wl.slots[slot].active && scale >= 60u && scale <= 600u) {
        if (g_wl.slots[slot].scale_120 != scale) {
            g_wl.slots[slot].scale_120 = scale;
            push_ev(10, slot, (int32_t)scale, 0, 0, 0, 0);
        }
    }
}
static const struct wp_fractional_scale_v1_listener frac_scale_listener = {
    .preferred_scale = frac_preferred_scale,
};

int32_t dms_wl_primary_output_scale(void);

static void attach_slot_scaling(WlSlot *s, int slot) {
    int32_t pscale = dms_wl_primary_output_scale();
    s->scale_120 = (uint32_t)(pscale > 0 ? pscale * 120 : 120);
    if (g_wl.viewporter && s->wl_surf) {
        s->viewport = wp_viewporter_get_viewport(g_wl.viewporter, s->wl_surf);
    }
    if (g_wl.frac_mgr && s->wl_surf) {
        s->frac_scale = wp_fractional_scale_manager_v1_get_fractional_scale(g_wl.frac_mgr, s->wl_surf);
        if (s->frac_scale) {
            wp_fractional_scale_v1_add_listener(s->frac_scale, &frac_scale_listener, (void *)(intptr_t)slot);
        }
    }
}

int32_t dms_wl_slot_scale_120(int32_t slot) {
    if (slot >= 0 && slot < MAX_SLOTS && g_wl.slots[slot].active && g_wl.slots[slot].scale_120 >= 60u) {
        return (int32_t)g_wl.slots[slot].scale_120;
    }
    int32_t pscale = dms_wl_primary_output_scale();
    return pscale > 0 ? pscale * 120 : 120;
}

int32_t dms_wl_primary_output_width(void) {
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (g_wl.outputs[i].active && g_wl.outputs[i].width > 0) return g_wl.outputs[i].width;
    }
    return 1920;
}

int32_t dms_wl_primary_output_height(void) {
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (g_wl.outputs[i].active && g_wl.outputs[i].height > 0) return g_wl.outputs[i].height;
    }
    return 1080;
}

int32_t dms_wl_primary_output_scale(void) {
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (g_wl.outputs[i].active && g_wl.outputs[i].scale > 0) return g_wl.outputs[i].scale;
    }
    return 1;
}

static void xdg_surf_cfg(void *data, struct xdg_surface *xs, uint32_t serial) {
    int slot = (int)(intptr_t)data;
    xdg_surface_ack_configure(xs, serial);
    if (slot >= 0 && slot < MAX_SLOTS && g_wl.slots[slot].active) {
        g_wl.slots[slot].configured = 1;
        push_ev(1, slot, (int32_t)g_wl.slots[slot].width, (int32_t)g_wl.slots[slot].height, 0, 0, 0);
    }
}
static const struct xdg_surface_listener xdg_surf_listener = { .configure = xdg_surf_cfg };

static void xdg_top_cfg(void *data, struct xdg_toplevel *top, int32_t w, int32_t h, struct wl_array *st) {
    (void)top; (void)st;
    int slot = (int)(intptr_t)data;
    if (slot >= 0 && slot < MAX_SLOTS && g_wl.slots[slot].active) {
        if (w > 0) g_wl.slots[slot].width = (uint32_t)w;
        if (h > 0) g_wl.slots[slot].height = (uint32_t)h;
    }
}
static void xdg_top_close(void *data, struct xdg_toplevel *top) {
    (void)top;
    int slot = (int)(intptr_t)data;
    push_ev(2, slot, 0, 0, 0, 0, 0);
}
static const struct xdg_toplevel_listener xdg_top_listener = { .configure = xdg_top_cfg, .close = xdg_top_close };

int32_t dms_wl_open_xdg_app(
    const uint8_t *title, size_t title_len,
    const uint8_t *app_id, size_t app_id_len,
    uint32_t width, uint32_t height, int32_t fullscreen
) {
    if (!g_wl.connected || !g_wl.wm_base) return -1;
    int slot = alloc_slot();
    if (slot < 0) return -1;
    WlSlot *s = &g_wl.slots[slot];
    memset(s, 0, sizeof(*s));
    s->active = 1;
    s->width = width;
    s->height = height;
    s->buffer_scale = 1;
    s->wl_surf = wl_compositor_create_surface(g_wl.compositor);
    attach_slot_scaling(s, slot);
    s->xdg_surf = xdg_wm_base_get_xdg_surface(g_wl.wm_base, s->wl_surf);
    xdg_surface_add_listener(s->xdg_surf, &xdg_surf_listener, (void *)(intptr_t)slot);
    s->xdg_top = xdg_surface_get_toplevel(s->xdg_surf);
    xdg_toplevel_add_listener(s->xdg_top, &xdg_top_listener, (void *)(intptr_t)slot);

    char tbuf[128];
    size_t n = (title && title_len > 0) ? (title_len < sizeof(tbuf) - 1 ? title_len : sizeof(tbuf) - 1) : 0;
    if (n > 0) memcpy(tbuf, title, n);
    tbuf[n] = '\0';
    xdg_toplevel_set_title(s->xdg_top, tbuf);

    char abuf[128];
    if (app_id && app_id_len > 0) {
        size_t an = app_id_len < sizeof(abuf) - 1 ? app_id_len : sizeof(abuf) - 1;
        memcpy(abuf, app_id, an);
        abuf[an] = '\0';
    } else {
        strcpy(abuf, "dms-blood");
    }
    xdg_toplevel_set_app_id(s->xdg_top, abuf);
    if (strcmp(abuf, "dms-blood-settings") == 0) {
        xdg_toplevel_set_min_size(s->xdg_top, 760, 560);
    }
    if (fullscreen) xdg_toplevel_set_fullscreen(s->xdg_top, NULL);

    wl_surface_commit(s->wl_surf);
    wl_display_flush(g_wl.display);
    return slot;
}

int32_t dms_wl_open_xdg(const uint8_t *title, size_t title_len, uint32_t width, uint32_t height, int32_t fullscreen) {
    static const uint8_t def_id[] = "dms-blood";
    return dms_wl_open_xdg_app(title, title_len, def_id, sizeof(def_id) - 1, width, height, fullscreen);
}

static void layer_cfg(void *data, struct zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t w, uint32_t h) {
    int slot = (int)(intptr_t)data;
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    if (slot >= 0 && slot < MAX_SLOTS && g_wl.slots[slot].active) {
        if (w > 0) g_wl.slots[slot].width = w;
        if (h > 0) g_wl.slots[slot].height = h;
        g_wl.slots[slot].configured = 1;
        push_ev(1, slot, (int32_t)g_wl.slots[slot].width, (int32_t)g_wl.slots[slot].height, 0, 0, 0);
    }
}
static void layer_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
    (void)ls;
    int slot = (int)(intptr_t)data;
    push_ev(2, slot, 0, 0, 0, 0, 0);
}
static const struct zwlr_layer_surface_v1_listener layer_listener = { .configure = layer_cfg, .closed = layer_closed };

int32_t dms_wl_output_count(void) {
    int n = 0;
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (g_wl.outputs[i].active && g_wl.outputs[i].output) n++;
    }
    return n;
}

int32_t dms_wl_open_layer_on_output(
    int32_t output_index,
    const uint8_t *ns, size_t ns_len,
    uint32_t layer, uint32_t anchor_mask,
    uint32_t width, uint32_t height,
    int32_t exclusive_zone, uint32_t kb_interactivity,
    int32_t margin_top, int32_t margin_right, int32_t margin_bottom, int32_t margin_left
) {
    if (!g_wl.connected || !g_wl.layer_shell) return -1;
    int slot = alloc_slot();
    if (slot < 0) return -1;
    WlSlot *s = &g_wl.slots[slot];
    memset(s, 0, sizeof(*s));
    s->active = 1;
    s->is_layer = 1;
    s->width = width;
    s->height = height;
    s->buffer_scale = 1;
    s->wl_surf = wl_compositor_create_surface(g_wl.compositor);
    attach_slot_scaling(s, slot);

    char nbuf[128];
    size_t n = ns_len < sizeof(nbuf) - 1 ? ns_len : sizeof(nbuf) - 1;
    memcpy(nbuf, ns, n);
    nbuf[n] = '\0';

    struct wl_output *target_out = NULL;
    int cur = 0;
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (g_wl.outputs[i].active && g_wl.outputs[i].output) {
            if (output_index < 0 || cur == output_index) {
                target_out = g_wl.outputs[i].output;
                break;
            }
            cur++;
        }
    }

    s->layer_surf = zwlr_layer_shell_v1_get_layer_surface(g_wl.layer_shell, s->wl_surf, target_out, layer, nbuf);
    if (!s->layer_surf) {
        if (s->frac_scale) wp_fractional_scale_v1_destroy(s->frac_scale);
        if (s->viewport) wp_viewport_destroy(s->viewport);
        wl_surface_destroy(s->wl_surf);
        memset(s, 0, sizeof(*s));
        return -1;
    }
    zwlr_layer_surface_v1_add_listener(s->layer_surf, &layer_listener, (void *)(intptr_t)slot);
    zwlr_layer_surface_v1_set_anchor(s->layer_surf, anchor_mask);
    zwlr_layer_surface_v1_set_size(s->layer_surf, width, height);
    zwlr_layer_surface_v1_set_exclusive_zone(s->layer_surf, exclusive_zone);
    zwlr_layer_surface_v1_set_keyboard_interactivity(s->layer_surf, kb_interactivity);
    zwlr_layer_surface_v1_set_margin(s->layer_surf, margin_top, margin_right, margin_bottom, margin_left);

    wl_surface_commit(s->wl_surf);
    wl_display_flush(g_wl.display);
    return slot;
}

int32_t dms_wl_open_layer(
    const uint8_t *ns, size_t ns_len,
    uint32_t layer, uint32_t anchor_mask,
    uint32_t width, uint32_t height,
    int32_t exclusive_zone, uint32_t kb_interactivity,
    int32_t margin_top, int32_t margin_right, int32_t margin_bottom, int32_t margin_left
) {
    return dms_wl_open_layer_on_output(
        -1, ns, ns_len, layer, anchor_mask, width, height,
        exclusive_zone, kb_interactivity, margin_top, margin_right, margin_bottom, margin_left
    );
}

int32_t dms_wl_slot_width(int32_t slot) {
    if (slot < 0 || slot >= MAX_SLOTS || !g_wl.slots[slot].active) return 0;
    return (int32_t)g_wl.slots[slot].width;
}

int32_t dms_wl_slot_height(int32_t slot) {
    if (slot < 0 || slot >= MAX_SLOTS || !g_wl.slots[slot].active) return 0;
    return (int32_t)g_wl.slots[slot].height;
}

/* Set exact clickable input region for a surface (w<=0 || h<=0 sets an EMPTY click-through region). */
void dms_wl_set_input_region(int32_t slot, int32_t x, int32_t y, int32_t w, int32_t h) {
    if (!g_wl.connected || !g_wl.compositor || slot < 0 || slot >= MAX_SLOTS || !g_wl.slots[slot].active) return;
    WlSlot *s = &g_wl.slots[slot];
    if (!s->wl_surf) return;
    struct wl_region *reg = wl_compositor_create_region(g_wl.compositor);
    if (!reg) return;
    if (w > 0 && h > 0) {
        wl_region_add(reg, x, y, w, h);
    }
    wl_surface_set_input_region(s->wl_surf, reg);
    wl_region_destroy(reg);
}

/* Set integer HiDPI buffer scale for a surface (wl_compositor v3+). */
void dms_wl_set_buffer_scale(int32_t slot, int32_t scale) {
    if (!g_wl.connected || slot < 0 || slot >= MAX_SLOTS || !g_wl.slots[slot].active) return;
    if (scale < 1) scale = 1;
    if (scale > 4) scale = 4;
    WlSlot *s = &g_wl.slots[slot];
    s->buffer_scale = scale;
    if (s->wl_surf && g_wl.compositor_ver >= 3u) {
        wl_surface_set_buffer_scale(s->wl_surf, scale);
    }
}

/* ── ext-session-lock-v1 protocol-compliant multi-output screen lock ── */

static void destroy_session_lock_obj(void) {
    if (!g_wl.session_lock) return;
    if (g_wl.session_locked) {
        ext_session_lock_v1_unlock_and_destroy(g_wl.session_lock);
    } else {
        ext_session_lock_v1_destroy(g_wl.session_lock);
    }
    g_wl.session_lock = NULL;
    g_wl.session_locked = 0;
}

static void close_all_lock_slots(void) {
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (g_wl.slots[i].active && g_wl.slots[i].is_lock) {
            dms_wl_close_slot(i);
        }
    }
}

static void lock_locked(void *data, struct ext_session_lock_v1 *lock) {
    (void)data; (void)lock;
    g_wl.session_locked = 1;
    push_ev(9, -1, 1, 0, 0, 0, 0);
}
static void lock_finished(void *data, struct ext_session_lock_v1 *lock) {
    (void)data;
    /* Per ext-session-lock-v1 spec: if locked was received, MUST use unlock_and_destroy; else destroy! */
    if (g_wl.session_lock == lock) {
        destroy_session_lock_obj();
    } else {
        g_wl.session_locked = 0;
    }
    close_all_lock_slots();
    push_ev(9, -1, 0, 0, 0, 0, 0);
}
static const struct ext_session_lock_v1_listener lock_listener = {
    .locked = lock_locked,
    .finished = lock_finished,
};

static void lock_surf_cfg(void *data, struct ext_session_lock_surface_v1 *ls, uint32_t serial, uint32_t w, uint32_t h) {
    (void)ls;
    int slot = (int)(intptr_t)data;
    if (slot >= 0 && slot < MAX_SLOTS && g_wl.slots[slot].active) {
        if (w > 0) g_wl.slots[slot].width = w;
        if (h > 0) g_wl.slots[slot].height = h;
        g_wl.slots[slot].configured = 1;
        g_wl.slots[slot].pending_lock_serial = serial;
        g_wl.slots[slot].has_pending_lock_serial = 1;
        push_ev(1, slot, (int32_t)g_wl.slots[slot].width, (int32_t)g_wl.slots[slot].height, 0, 0, 0);
    }
}
static const struct ext_session_lock_surface_v1_listener lock_surf_listener = {
    .configure = lock_surf_cfg,
};

static int create_lock_surface_for_output(int out_idx) {
    if (!g_wl.session_lock || out_idx < 0 || out_idx >= MAX_OUTPUTS) return -1;
    WlOutputInfo *out = &g_wl.outputs[out_idx];
    if (!out->active || !out->output) return -1;
    /* Prevent duplicate_output protocol error. */
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (g_wl.slots[i].active && g_wl.slots[i].is_lock && g_wl.slots[i].lock_output_name == out->name) {
            return i;
        }
    }
    int slot = alloc_slot();
    if (slot < 0) return -1;

    WlSlot *s = &g_wl.slots[slot];
    memset(s, 0, sizeof(*s));
    s->active = 1;
    s->is_lock = 1;
    s->lock_output_name = out->name;
    s->width = out->width > 0 ? (uint32_t)out->width : 1280u;
    s->height = out->height > 0 ? (uint32_t)out->height : 720u;
    s->buffer_scale = 1;
    s->configured = 0;
    s->wl_surf = wl_compositor_create_surface(g_wl.compositor);
    if (!s->wl_surf) {
        memset(s, 0, sizeof(*s));
        return -1;
    }
    attach_slot_scaling(s, slot);
    s->lock_surf = ext_session_lock_v1_get_lock_surface(g_wl.session_lock, s->wl_surf, out->output);
    if (!s->lock_surf) {
        if (s->frac_scale) wp_fractional_scale_v1_destroy(s->frac_scale);
        if (s->viewport) wp_viewport_destroy(s->viewport);
        wl_surface_destroy(s->wl_surf);
        memset(s, 0, sizeof(*s));
        return -1;
    }
    ext_session_lock_surface_v1_add_listener(s->lock_surf, &lock_surf_listener, (void *)(intptr_t)slot);
    /* Per ext-session-lock-v1 protocol: NEVER commit before receiving & acking the first configure! */
    return slot;
}

int32_t dms_wl_lock_session(void) {
    if (!g_wl.connected || !g_wl.lock_mgr) return -1;
    if (g_wl.session_lock) return -1;

    int active_outputs = 0;
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (g_wl.outputs[i].active && g_wl.outputs[i].output) active_outputs++;
    }
    if (active_outputs == 0) return -1;

    g_wl.session_lock = ext_session_lock_manager_v1_lock(g_wl.lock_mgr);
    if (!g_wl.session_lock) return -1;
    g_wl.session_locked = 0;
    ext_session_lock_v1_add_listener(g_wl.session_lock, &lock_listener, NULL);

    int primary_slot = -1;
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (g_wl.outputs[i].active && g_wl.outputs[i].output) {
            int sl = create_lock_surface_for_output(i);
            if (sl >= 0 && primary_slot < 0) primary_slot = sl;
        }
    }
    if (primary_slot < 0) {
        destroy_session_lock_obj();
        return -1;
    }
    wl_display_flush(g_wl.display);
    return primary_slot;
}

int32_t dms_wl_is_lock_slot(int32_t slot) {
    if (slot < 0 || slot >= MAX_SLOTS || !g_wl.slots[slot].active) return 0;
    return g_wl.slots[slot].is_lock ? 1 : 0;
}

int32_t dms_wl_slot_is_configured(int32_t slot) {
    if (slot < 0 || slot >= MAX_SLOTS || !g_wl.slots[slot].active) return 0;
    return g_wl.slots[slot].configured ? 1 : 0;
}

int32_t dms_wl_lock_slots_count(void) {
    int n = 0;
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (g_wl.slots[i].active && g_wl.slots[i].is_lock) n++;
    }
    return n;
}

int32_t dms_wl_lock_slot_at(int32_t index) {
    if (index < 0) return -1;
    int cur = 0;
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (g_wl.slots[i].active && g_wl.slots[i].is_lock) {
            if (cur == index) return i;
            cur++;
        }
    }
    return -1;
}

void dms_wl_unlock_session(int32_t slot) {
    (void)slot;
    if (!g_wl.connected) return;
    destroy_session_lock_obj();
    close_all_lock_slots();
    wl_display_flush(g_wl.display);
}

static void shm_buf_destroy(ShmBuf *sb) {
    if (sb->buf) wl_buffer_destroy(sb->buf);
    if (sb->mem) munmap(sb->mem, sb->bytes);
    memset(sb, 0, sizeof(*sb));
}

static void buf_release(void *data, struct wl_buffer *buf) {
    (void)buf;
    ShmBuf *sb = (ShmBuf *)data;
    if (!sb) return;
    sb->busy = 0;
    /* Reclaim huge (>= 8 MiB) SHM buffers (full-screen 1440p/4K wallpaper & lock) immediately on release,
     * while letting 2x DPI animating popouts (~5.6 MiB) reuse double buffers without memfd_create churn.
     * Idle popout buffers are still reclaimed cleanly by dms_wl_trim_all_idle_shm(). */
    if (sb->bytes >= 8u * 1024u * 1024u) {
        shm_buf_destroy(sb);
    }
}
static const struct wl_buffer_listener buf_listener = { .release = buf_release };

static int acquire_shm_buf_index(WlSlot *s, uint32_t width, uint32_t height, int *out_fresh) {
    size_t stride = (size_t)width * 4u;
    size_t bytes = stride * (size_t)height;
    int pick = -1;
    for (int i = 0; i < MAX_SHM_BUFS; i++) {
        if (!s->shm_bufs[i].busy && s->shm_bufs[i].buf && s->shm_bufs[i].width == width && s->shm_bufs[i].height == height) {
            pick = i;
            break;
        }
    }
    if (pick < 0) {
        for (int i = 0; i < MAX_SHM_BUFS; i++) {
            if (!s->shm_bufs[i].busy) { pick = i; break; }
        }
    }
    if (pick < 0) {
        wl_display_dispatch_pending(g_wl.display);
        for (int i = 0; i < MAX_SHM_BUFS; i++) {
            if (!s->shm_bufs[i].busy) { pick = i; break; }
        }
    }
    if (pick < 0) return -1;

    ShmBuf *sb = &s->shm_bufs[pick];
    if (sb->buf && sb->width == width && sb->height == height && sb->mem) {
        if (out_fresh) *out_fresh = 0;
        return pick;
    }
    shm_buf_destroy(sb);
    int fd = memfd_create("dms-blood-shm", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)bytes) < 0) { close(fd); return -1; }
    void *mem = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mem == MAP_FAILED) { close(fd); return -1; }
    struct wl_shm_pool *pool = wl_shm_create_pool(g_wl.shm, fd, (int32_t)bytes);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, (int32_t)width, (int32_t)height, (int32_t)stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    sb->buf = buf;
    sb->mem = mem;
    sb->bytes = bytes;
    sb->width = width;
    sb->height = height;
    sb->busy = 0;
    wl_buffer_add_listener(buf, &buf_listener, sb);
    if (out_fresh) *out_fresh = 1;
    return pick;
}

static void frame_done(void *data, struct wl_callback *cb, uint32_t time) {
    (void)time;
    wl_callback_destroy(cb);
    int slot = (int)(intptr_t)data;
    if (slot >= 0 && slot < MAX_SLOTS && g_wl.slots[slot].active) {
        g_wl.slots[slot].frame_cb = NULL;
        g_wl.slots[slot].frame_pending = 0;
        push_ev(7, slot, 0, 0, 0, 0, 0);
    }
}
static const struct wl_callback_listener frame_listener = { .done = frame_done };

int32_t dms_wl_commit_pixels_damage(
    int32_t slot,
    const uint32_t *pixels, size_t pixels_len,
    uint32_t width, uint32_t height,
    int32_t dx, int32_t dy, int32_t dw, int32_t dh,
    int32_t want_frame
) {
    if (!g_wl.connected || slot < 0 || slot >= MAX_SLOTS || !g_wl.slots[slot].active) return -1;
    if (!pixels || width == 0 || height == 0 || (size_t)width * (size_t)height > pixels_len) return -1;

    WlSlot *s = &g_wl.slots[slot];
    /* Wayland protocol requirement for xdg_surface, zwlr_layer_surface_v1, and ext_session_lock_surface_v1:
     * NEVER attach/commit a buffer before the compositor's first configure event! */
    if (!s->configured) return -3;
    if (s->is_lock) {
        if (!s->viewport) {
            uint32_t sc = (uint32_t)(s->buffer_scale > 0 ? s->buffer_scale : 1);
            if (width != s->width * sc || height != s->height * sc) return -3;
        }
    }

    int is_fresh = 1;
    int pick = acquire_shm_buf_index(s, width, height, &is_fresh);
    if (pick < 0) return -2; /* All buffers temporarily busy; caller keeps dirty flag and retries! */
    ShmBuf *sb = &s->shm_bufs[pick];

    int use_partial = (!is_fresh && dw > 0 && dh > 0 && dx >= 0 && dy >= 0 &&
                       (uint32_t)(dx + dw) <= width && (uint32_t)(dy + dh) <= height);
    if (use_partial) {
        uint32_t *dst = (uint32_t *)sb->mem;
        size_t row_bytes = (size_t)dw * 4u;
        for (int32_t row = 0; row < dh; row++) {
            size_t off = (size_t)(dy + row) * (size_t)width + (size_t)dx;
            memcpy(dst + off, pixels + off, row_bytes);
        }
    } else {
        memcpy(sb->mem, pixels, sb->bytes);
        dx = 0;
        dy = 0;
        dw = (int32_t)width;
        dh = (int32_t)height;
    }
    sb->busy = 1;

    if (s->is_lock && s->has_pending_lock_serial && s->lock_surf) {
        ext_session_lock_surface_v1_ack_configure(s->lock_surf, s->pending_lock_serial);
        s->has_pending_lock_serial = 0;
    }

    wl_surface_attach(s->wl_surf, sb->buf, 0, 0);
    if (g_wl.compositor_ver >= 4u) {
        wl_surface_damage_buffer(s->wl_surf, dx, dy, dw, dh);
    } else {
        int32_t sc = s->buffer_scale > 0 ? s->buffer_scale : 1;
        wl_surface_damage(s->wl_surf, dx / sc, dy / sc, (dw + sc - 1) / sc, (dh + sc - 1) / sc);
    }
    if (want_frame && !s->frame_pending) {
        s->frame_pending = 1;
        s->frame_cb = wl_surface_frame(s->wl_surf);
        wl_callback_add_listener(s->frame_cb, &frame_listener, (void *)(intptr_t)slot);
    }
    wl_surface_commit(s->wl_surf);

    if (!want_frame) {
        if (sb->bytes >= 4u * 1024u * 1024u && sb->mem) {
            /* Unmap static >= 4 MiB SHM buffers (wallpaper / lock) from client address space right
             * after commit; the compositor keeps its own wl_shm_pool fd reference (-8.3 MB RssShmem!). */
            munmap(sb->mem, sb->bytes);
            sb->mem = NULL;
        }
        for (int i = 0; i < MAX_SHM_BUFS; i++) {
            if (i != pick && !s->shm_bufs[i].busy && s->shm_bufs[i].buf) {
                shm_buf_destroy(&s->shm_bufs[i]);
            }
        }
    }
    wl_display_flush(g_wl.display);
    return 0;
}

int32_t dms_wl_commit_pixels(int32_t slot, const uint32_t *pixels, size_t pixels_len, uint32_t width, uint32_t height, int32_t want_frame) {
    return dms_wl_commit_pixels_damage(slot, pixels, pixels_len, width, height, 0, 0, (int32_t)width, (int32_t)height, want_frame);
}

int32_t dms_wl_commit_pixels_scaled(
    int32_t slot,
    const uint32_t *pixels, size_t pixels_len,
    uint32_t phys_w, uint32_t phys_h,
    uint32_t logical_w, uint32_t logical_h,
    int32_t want_frame
) {
    if (!g_wl.connected || slot < 0 || slot >= MAX_SLOTS || !g_wl.slots[slot].active) return -1;
    WlSlot *s = &g_wl.slots[slot];
    if (s->viewport && logical_w > 0 && logical_h > 0) {
        if (s->buffer_scale != 1 && g_wl.compositor_ver >= 3u) {
            s->buffer_scale = 1;
            wl_surface_set_buffer_scale(s->wl_surf, 1);
        }
        wp_viewport_set_destination(s->viewport, (int32_t)logical_w, (int32_t)logical_h);
    } else if (logical_w > 0 && phys_w >= logical_w && g_wl.compositor_ver >= 3u) {
        int32_t isc = (int32_t)((phys_w + logical_w / 2u) / logical_w);
        if (isc < 1) isc = 1;
        if (isc > 4) isc = 4;
        if (s->buffer_scale != isc) {
            s->buffer_scale = isc;
            wl_surface_set_buffer_scale(s->wl_surf, isc);
        }
    }
    return dms_wl_commit_pixels_damage(slot, pixels, pixels_len, phys_w, phys_h, 0, 0, (int32_t)phys_w, (int32_t)phys_h, want_frame);
}

void dms_wl_trim_idle_shm(int32_t slot) {
    if (!g_wl.connected || slot < 0 || slot >= MAX_SLOTS || !g_wl.slots[slot].active) return;
    WlSlot *s = &g_wl.slots[slot];
    int kept = 0;
    for (int i = 0; i < MAX_SHM_BUFS; i++) {
        if (!s->shm_bufs[i].buf) continue;
        if (s->shm_bufs[i].busy) {
            kept++;
        } else if (kept > 0 || s->shm_bufs[i].bytes >= 1024u * 1024u) {
            shm_buf_destroy(&s->shm_bufs[i]);
        } else {
            kept++;
        }
    }
    wl_display_flush(g_wl.display);
}

void dms_wl_trim_all_idle_shm(void) {
    if (!g_wl.connected) return;
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (g_wl.slots[i].active) dms_wl_trim_idle_shm(i);
    }
}

void dms_wl_close_slot(int32_t slot) {
    if (!g_wl.connected || slot < 0 || slot >= MAX_SLOTS || !g_wl.slots[slot].active) return;
    WlSlot *s = &g_wl.slots[slot];
    if (g_wl.pointer_slot == slot) { g_wl.pointer_slot = -1; g_wl.cursor_shape = 0; }
    if (g_wl.keyboard_slot == slot) {
        g_wl.keyboard_slot = -1;
        g_wl.repeat_active = 0;
    }
    purge_slot_events(slot);
    if (s->frame_cb) wl_callback_destroy(s->frame_cb);
    /* Explicitly unmap regular configured layer/xdg surfaces (attach NULL buffer + commit)
     * BEFORE destroy so Niri's GPU blur clears immediately with zero lingering ghost frame.
     * NEVER attach a NULL buffer to ext_session_lock_surface_v1 — per ext-session-lock-v1 spec,
     * attaching NULL to a lock surface is a fatal protocol error (`null_buffer`)! */
    if (s->wl_surf && !s->is_lock && s->configured) {
        wl_surface_attach(s->wl_surf, NULL, 0, 0);
        wl_surface_commit(s->wl_surf);
    }
    for (int i = 0; i < MAX_SHM_BUFS; i++) shm_buf_destroy(&s->shm_bufs[i]);
    if (s->frac_scale) wp_fractional_scale_v1_destroy(s->frac_scale);
    if (s->viewport) wp_viewport_destroy(s->viewport);
    if (s->lock_surf) ext_session_lock_surface_v1_destroy(s->lock_surf);
    if (s->layer_surf) zwlr_layer_surface_v1_destroy(s->layer_surf);
    if (s->xdg_top) xdg_toplevel_destroy(s->xdg_top);
    if (s->xdg_surf) xdg_surface_destroy(s->xdg_surf);
    if (s->wl_surf) wl_surface_destroy(s->wl_surf);
    memset(s, 0, sizeof(*s));
    /* Per ext-session-lock-v1 spec: NEVER destroy session_lock when the last output unplugs!
     * Keep the lock engaged until authenticated unlock_session(), lock_finished, or disconnect. */
    wl_display_flush(g_wl.display);
}

static void log_wl_error(const char *where) {
    if (!g_wl.display) return;
    int err = wl_display_get_error(g_wl.display);
    if (err == EPROTO) {
        const struct wl_interface *iface = NULL;
        uint32_t id = 0;
        uint32_t code = wl_display_get_protocol_error(g_wl.display, &iface, &id);
        fprintf(stderr, "dms-wl: protocol error in %s: %s#%u code=%u\n",
                where, iface ? iface->name : "?", id, code);
    } else if (err != 0) {
        fprintf(stderr, "dms-wl: display error in %s: errno=%d (%s)\n", where, err, strerror(err));
    }
}

int32_t dms_wl_poll_multi5(
    int32_t timeout_ms,
    int32_t extra_fd0,
    int32_t extra_fd1,
    int32_t extra_fd2,
    int32_t extra_fd3,
    int32_t extra_fd4
) {
    if (!g_wl.connected || !g_wl.display) return -1;

    int32_t eff_timeout = timeout_ms;
    if (g_wl.repeat_active && g_wl.repeat_rate > 0) {
        int64_t now = monotonic_ms();
        int64_t rem = g_wl.repeat_next_ms - now;
        if (rem <= 0) {
            eff_timeout = 0;
        } else if (eff_timeout < 0 || rem < eff_timeout) {
            eff_timeout = (int32_t)rem;
        }
    }

    while (wl_display_prepare_read(g_wl.display) != 0) {
        if (wl_display_dispatch_pending(g_wl.display) < 0) {
            log_wl_error("dispatch_pending");
            return -1;
        }
    }
    if (wl_display_flush(g_wl.display) < 0 && errno != EAGAIN) {
        log_wl_error("flush");
        wl_display_cancel_read(g_wl.display);
        return -1;
    }

    struct pollfd pfds[6];
    int nfds = 1;
    pfds[0].fd = wl_display_get_fd(g_wl.display);
    pfds[0].events = POLLIN;
    pfds[0].revents = 0;
    int extras[5] = { extra_fd0, extra_fd1, extra_fd2, extra_fd3, extra_fd4 };
    int idxs[5] = { -1, -1, -1, -1, -1 };
    for (int i = 0; i < 5; i++) {
        if (extras[i] >= 0) {
            idxs[i] = nfds++;
            pfds[idxs[i]].fd = extras[i];
            pfds[idxs[i]].events = POLLIN;
            pfds[idxs[i]].revents = 0;
        }
    }

    int pr = poll(pfds, (nfds_t)nfds, eff_timeout);
    int32_t mask = 0;
    if (pr > 0 && (pfds[0].revents & (POLLIN | POLLERR | POLLHUP))) {
        if (wl_display_read_events(g_wl.display) < 0) {
            log_wl_error("read_events");
            return -1;
        }
        if (wl_display_dispatch_pending(g_wl.display) < 0) {
            log_wl_error("dispatch_after_read");
            return -1;
        }
    } else {
        wl_display_cancel_read(g_wl.display);
    }

    if (pr > 0) {
        for (int i = 0; i < 5; i++) {
            if (idxs[i] >= 0 && (pfds[idxs[i]].revents & (POLLIN | POLLHUP | POLLERR))) {
                mask |= (1 << (i + 1));
            }
        }
    }

    if (g_wl.repeat_active && g_wl.repeat_rate > 0 && g_wl.keyboard_slot == g_wl.repeat_slot) {
        int64_t now = monotonic_ms();
        if (now >= g_wl.repeat_next_ms) {
            push_ev(6, g_wl.repeat_slot, g_wl.repeat_utf8_len, (int32_t)g_wl.mod_mask, 1, g_wl.repeat_sym, g_wl.repeat_utf8_packed);
            int32_t period = 1000 / g_wl.repeat_rate;
            if (period < 15) period = 15;
            g_wl.repeat_next_ms = now + period;
        }
    }

    if (g_wl.ev_head != g_wl.ev_tail) mask |= 1;
    return mask;
}

int32_t dms_wl_poll_multi3(int32_t timeout_ms, int32_t extra_fd0, int32_t extra_fd1, int32_t extra_fd2) {
    return dms_wl_poll_multi5(timeout_ms, extra_fd0, extra_fd1, extra_fd2, -1, -1);
}

int32_t dms_wl_poll_multi(int32_t timeout_ms, int32_t extra_fd0, int32_t extra_fd1) {
    return dms_wl_poll_multi3(timeout_ms, extra_fd0, extra_fd1, -1);
}

int32_t dms_wl_poll(int32_t timeout_ms) {
    int32_t m = dms_wl_poll_multi(timeout_ms, -1, -1);
    if (m < 0) return -1;
    return (m & 1) ? 1 : 0;
}

int32_t dms_wl_pop_event(int32_t *out_fields, size_t out_len) {
    if (out_len < 7 || g_wl.ev_head == g_wl.ev_tail) return 0;
    WlQueuedEvent e = g_wl.events[g_wl.ev_head];
    g_wl.ev_head = (g_wl.ev_head + 1) % EVENT_CAP;
    out_fields[0] = e.kind;
    out_fields[1] = e.slot;
    out_fields[2] = e.a;
    out_fields[3] = e.b;
    out_fields[4] = e.c;
    out_fields[5] = (int32_t)e.u0;
    out_fields[6] = (int32_t)e.u1;
    return 1;
}

/* Send native Wayland Ctrl+V via zwp_virtual_keyboard_v1 so clicking any clipboard image/text
 * auto-pastes directly into the focused text input (Antigravity, Electron, GTK, Qt, Firefox, etc.)!
 * Uses Niri's own verified xkb_keymap (or a fresh xkbcommon-compiled default keymap) so xkbcommon
 * can NEVER reject the keymap or disconnect dms-blood! */
int32_t dms_wl_send_ctrl_v(void) {
    if (!g_wl.connected || !g_wl.vk_mgr || !g_wl.seat || !g_wl.xkb_ctx) return 0;

    struct xkb_keymap *owned_km = NULL;
    struct xkb_keymap *km = g_wl.xkb_keymap;
    if (!km) {
        owned_km = xkb_keymap_new_from_names(g_wl.xkb_ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
        km = owned_km;
    }
    if (!km) return 0;

    uint32_t ctrl_mask = 4u;
    xkb_mod_index_t ctrl_idx = xkb_keymap_mod_get_index(km, XKB_MOD_NAME_CTRL);
    if (ctrl_idx != XKB_MOD_INVALID && ctrl_idx < 32u) {
        ctrl_mask = (1u << ctrl_idx);
    }

    uint32_t evdev_v = 47u; /* Fallback: QWERTY KEY_V */
    uint32_t v_group = 0u;
    xkb_keycode_t min_kc = xkb_keymap_min_keycode(km);
    xkb_keycode_t max_kc = xkb_keymap_max_keycode(km);
    xkb_layout_index_t total_layouts = xkb_keymap_num_layouts(km);
    int found_v = 0;
    /* Search layout-major so layout 0 is preferred, and record the matching group for modifiers(). */
    for (xkb_layout_index_t l = 0; l < total_layouts && !found_v; l++) {
        for (xkb_keycode_t kc = min_kc; kc <= max_kc && !found_v; kc++) {
            if (l >= xkb_keymap_num_layouts_for_key(km, kc)) continue;
            const xkb_keysym_t *syms = NULL;
            int nsyms = xkb_keymap_key_get_syms_by_level(km, kc, l, 0, &syms);
            for (int si = 0; si < nsyms; si++) {
                if (syms[si] == XKB_KEY_v && kc >= 8u) {
                    evdev_v = (uint32_t)(kc - 8u);
                    v_group = (uint32_t)l;
                    found_v = 1;
                    break;
                }
            }
        }
    }

    char *km_str = xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1);
    if (owned_km) xkb_keymap_unref(owned_km);
    if (!km_str || km_str[0] == '\0') {
        free(km_str);
        return 0;
    }

    size_t km_len = strlen(km_str) + 1;
    int fd = memfd_create("dms-vk-keymap", MFD_CLOEXEC);
    if (fd < 0) {
        free(km_str);
        return 0;
    }
    if (ftruncate(fd, (off_t)km_len) != 0) {
        close(fd);
        free(km_str);
        return 0;
    }
    size_t written = 0;
    while (written < km_len) {
        ssize_t w = write(fd, km_str + written, km_len - written);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            close(fd);
            free(km_str);
            return 0;
        }
        written += (size_t)w;
    }
    free(km_str);
    lseek(fd, 0, SEEK_SET);

    struct zwp_virtual_keyboard_v1 *vk = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(g_wl.vk_mgr, g_wl.seat);
    if (!vk) {
        close(fd);
        return 0;
    }
    zwp_virtual_keyboard_v1_keymap(vk, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)km_len);
    close(fd);

    struct timespec ts_now;
    clock_gettime(CLOCK_MONOTONIC, &ts_now);
    uint32_t ts = (uint32_t)((uint64_t)ts_now.tv_sec * 1000u + (uint64_t)ts_now.tv_nsec / 1000000u);
    zwp_virtual_keyboard_v1_modifiers(vk, ctrl_mask, 0u, 0u, v_group);
    zwp_virtual_keyboard_v1_key(vk, ts, evdev_v, WL_KEYBOARD_KEY_STATE_PRESSED);
    zwp_virtual_keyboard_v1_key(vk, ts + 10u, evdev_v, WL_KEYBOARD_KEY_STATE_RELEASED);
    zwp_virtual_keyboard_v1_modifiers(vk, 0u, 0u, 0u, 0u);
    wl_display_flush(g_wl.display);
    zwp_virtual_keyboard_v1_destroy(vk);
    wl_display_flush(g_wl.display);
    return 1;
}

/* Set cursor shape via cursor-shape-v1: 1=default, 4=pointer (hand), 9=text. */
void dms_wl_set_cursor_shape(int32_t shape) {
    if (!g_wl.connected || !g_wl.display || g_wl.pointer_slot < 0) return;
    if (shape != 1 && shape != 4 && shape != 9) shape = 1;
    if (g_wl.cursor_shape == shape) return;
    ensure_cursor_shape_dev();
    if (!g_wl.cursor_dev) return;
    wl_proxy_marshal_flags(
        (struct wl_proxy *)g_wl.cursor_dev, 1,
        NULL,
        wl_proxy_get_version((struct wl_proxy *)g_wl.cursor_dev),
        0, g_wl.pointer_enter_serial, (uint32_t)shape);
    g_wl.cursor_shape = shape;
    wl_display_flush(g_wl.display);
}

void dms_wl_disconnect(void) {
    if (!g_wl.connected) return;
    destroy_session_lock_obj();
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (g_wl.slots[i].active) dms_wl_close_slot(i);
    }
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (g_wl.outputs[i].active && g_wl.outputs[i].output) {
            wl_output_destroy(g_wl.outputs[i].output);
        }
    }
    if (g_wl.xkb_state) xkb_state_unref(g_wl.xkb_state);
    if (g_wl.xkb_keymap) xkb_keymap_unref(g_wl.xkb_keymap);
    if (g_wl.xkb_ctx) xkb_context_unref(g_wl.xkb_ctx);
    if (g_wl.cursor_dev) {
        wl_proxy_marshal_flags((struct wl_proxy *)g_wl.cursor_dev, 0, NULL,
            wl_proxy_get_version((struct wl_proxy *)g_wl.cursor_dev), WL_MARSHAL_FLAG_DESTROY);
    }
    if (g_wl.cursor_mgr) {
        wl_proxy_marshal_flags((struct wl_proxy *)g_wl.cursor_mgr, 0, NULL,
            wl_proxy_get_version((struct wl_proxy *)g_wl.cursor_mgr), WL_MARSHAL_FLAG_DESTROY);
    }
    if (g_wl.pointer) wl_pointer_destroy(g_wl.pointer);
    if (g_wl.keyboard) wl_keyboard_destroy(g_wl.keyboard);
    if (g_wl.seat) wl_seat_destroy(g_wl.seat);
    if (g_wl.frac_mgr) wp_fractional_scale_manager_v1_destroy(g_wl.frac_mgr);
    if (g_wl.vk_mgr) zwp_virtual_keyboard_manager_v1_destroy(g_wl.vk_mgr);
    if (g_wl.viewporter) wp_viewporter_destroy(g_wl.viewporter);
    if (g_wl.lock_mgr) ext_session_lock_manager_v1_destroy(g_wl.lock_mgr);
    if (g_wl.layer_shell) zwlr_layer_shell_v1_destroy(g_wl.layer_shell);
    if (g_wl.wm_base) xdg_wm_base_destroy(g_wl.wm_base);
    if (g_wl.shm) wl_shm_destroy(g_wl.shm);
    if (g_wl.compositor) wl_compositor_destroy(g_wl.compositor);
    if (g_wl.registry) wl_registry_destroy(g_wl.registry);
    if (g_wl.display) wl_display_disconnect(g_wl.display);
    memset(&g_wl, 0, sizeof(g_wl));
}
