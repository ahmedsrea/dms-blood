# dms-blood

A native **Blood** (`v0.0.25`) port of `dms-rs` and `dms-greeter` for **Niri**, featuring zero-RC ownership, exact closed-form analytic harmonic springs, a pure-Blood premultiplied `ARGB8888` SDF software renderer with FreeType typography (`libfreetype`, `libpng`, `libjpeg` — no Fontconfig overhead), native Wayland `wlr-layer-shell-v1` + `ext-session-lock-v1` + `xdg-shell` support, real Linux PAM lock-screen authentication, and live-switchable **Tinycast Glass / DMS Material 3** styling.

## Architecture & Workspace Layout

- `pkg/dms_core` (`dms.core`): `Color`, premultiplied `ARGB8888` Porter-Duff blending (`@budget(max_heap_allocs: 0)`), HSL & Material 3 tonal palette generator, all 8 stock DMS themes, downsampled RGB wallpaper seed extractor, official Blood `toml` package-backed `DmsConfig` with preset-before-override loading & atomic persistence, `GreeterSyncState`, exact civil calendar + `strftime` formatter, JSON IPC protocol, and OS-accurate `std.perf.rss_bytes()` RSS reporting.
- `pkg/dms_anim` (`dms.anim`): Zero-allocation exact closed-form analytic damped harmonic `Spring` (unconditionally stable across all positive stiffness/damping/mass & `dt`), `AnimatedColor`, and Material 3 cubic-bezier easing curves.
- `pkg/dms_ui` (`dms.ui`): Bounds-capped premultiplied `ARGB8888` `Pixmap`, 4-corner-only SDF rounded rects, crescent moons, radial glows, soft elevation shadows, FreeType direct-path variable-weight typography + ping-pong generation-safe glyph arena + strict RFC 3629 UTF-8 + Unicode ellipsis (`csrc/dms_font.c`), PNG/JPEG wallpaper decoder & cover/contain scaler, `libpng` export, 27 procedural vector icons, Material 3 + Tinycast Glass widgets, and `HitMap`.
- `pkg/dms_services` (`dms.services`): All 11 Niri `EventStream` JSON events (`std.json.Cursor`) + non-blocking live `NiriStream` client & Niri Unix-socket actions, `$XDG_DATA_DIRS` `.desktop` discovery with quote/escape-aware `Exec` tokenizer + `TryExec` + `Terminal=true` detached launching, recursive-descent calculator, emoji catalog, system-scoped sysfs battery/brightness readers, `wpctl`/`brightnessctl`/`playerctl`/`wl-copy`/`systemctl` system hooks, and native POSIX/PAM/NSS/async-greetd C bridge (`csrc/dms_sys.c`).
- `pkg/dms_wayland` (`dms.wayland`): Lazy `SurfacePool`, `TickResult`, typed `Host` service, plus native Wayland C FFI backend (`csrc/dms_wl.c`) binding `libwayland-client`, `xdg-shell`, `wlr-layer-shell-v1` (anchors, margins, exclusive zones, outputs), `ext-session-lock-v1` (lock/unlock/finished lifecycle), release-driven triple-buffered `wl_shm`, version-gated `damage_buffer`, coalesced event queue, key repeat, modifier masks, `pointer_leave`, `axis_value120`, `libxkbcommon`, and single-syscall multiplexed `poll_multi()`.
- `apps/dms-blood` (`dms.shell` -> `bin/dms-blood`): Unified Wayland `wlr-layer-shell-v1` + `ext-session-lock-v1` + nonblocking Unix-socket IPC + Niri `EventStream` daemon, live `--preview` window, CLI (`--print-niri-snippet`, `doctor`, `audit`, `ctl ...`), and all 9 Material 3 / Tinycast Glass views (Status Bar, Launcher with Apps/Clipboard/Emoji/Dmenu/Calculator, Control Center with draggable sliders & media strip, Notifications, Power Menu, Clipboard History, Calendar, Wallpaper Picker, Window Switcher, Settings, OSD, and PAM Lock Screen).
- `apps/dms-greeter` (`dms.greeter` -> `bin/dms-greeter-blood`): Native Wayland `greetd` login greeter (exclusive fullscreen `wlr-layer-shell-v1` overlay in production, `xdg-shell` in `--preview`/`--windowed`), non-blocking background pthread `greetd` auth worker with poll deadlines, cancellation & `explicit_bzero` password wiping, NSS (`getpwent`) user discovery, `$XDG_DATA_DIRS` session discovery, `GreeterSyncState` wallpaper/theme sync, scrollable keyboard-navigable session dropdown, and power controls.
- `scripts/dms-blood-session` & `scripts/install.sh`: Niri session wrapper and installer for `dms-blood`, `dms-greeter-blood`, and `dms-blood-session`.

## Measured Benchmarks (Linux x86-64, Niri `wayland-1`, Blood `v0.0.25`)

All CLI/audit timings use a `vfork` + `wait4(RUSAGE)` harness (no fork-inherited RSS inflation). Live Wayland idle numbers were measured directly on `wayland-1` via `/proc/<pid>/status` (`VmRSS`/`VmHWM`) and `/proc/<pid>/stat` CPU ticks over a 2.0 s idle window after startup settle.

| Benchmark | `dms-rs` / `dms-greeter` (Rust) | `dms-blood` / `dms-greeter-blood` (Blood) | Comparison |
|---|---:|---:|---|
| Shell binary size | `12.05 MiB` (12,630,616 B) | **`1.59 MiB`** (1,663,472 B) | **7.6× smaller** |
| Greeter binary size | `5.94 MiB` (6,231,272 B) | **`1.20 MiB`** (1,255,088 B) | **5.0× smaller** |
| `doctor` wall / CPU (5 runs) | `897.71 ms` / `391.73 ms` | **`11.32 ms` / `6.08 ms`** | **79× faster wall, 64× less CPU** |
| `doctor` peak RSS (5 runs) | `10.42 MiB` | **`5.05 MiB`** | **2.1× less RAM** |
| Headless IPC daemon idle (2 s) | — | **`5.11 MiB` RSS / `0` CPU ticks** | `0.00%` idle CPU |
| Live Wayland shell (`wlr-layer-shell` bar, 2 s idle) | — | **`10.81 MiB` RSS / `3.74 MiB` PSS / `0` ticks** | **`0.00%` idle CPU**, `10.96 MiB` peak HWM |
| Live Wayland `--preview` (2 s idle) | `58.76 MiB` RSS / `48.41 MiB` PSS (`113.88 MiB` peak) / `200` ticks | **`17.23 MiB` RSS / `6.98 MiB` PSS (`21.59 MiB` peak) / `0` ticks** | **6.9× less PSS, 3.4× less RSS, 5.3× less peak RAM, `0` vs `200` idle ticks** |
| Live Wayland greeter `--preview --windowed` (2 s idle) | `17.45 MiB` RSS / `12.16 MiB` PSS (`20.82 MiB` peak) / `0` ticks | **`17.66 MiB` RSS / `6.53 MiB` PSS (`22.02 MiB` peak) / `0` ticks** | **1.86× less true RAM (PSS)**, both `0.00%` idle CPU |
| Visual `audit` (3 runs, peak RSS / CPU) | `29.02 MiB` / `931.65 ms` (29 mixed-size PNGs) | **`18.11 MiB` / `338.03 ms`** (10 × 1280×720 PNGs) | **38% less peak RAM** (note different audit frame sets) |
| Greeter `--audit` (3 runs, 2 × 1280×720 PNGs) | — | **`17.80 MiB` / `116.44 ms`** | `~58 ms/frame` incl. PNG encode |

## Build, Test & Run

```sh
export PATH="$HOME/.blood/bin:$PATH"
cd dms-blood

blood check
blood lint
blood test

blood build dms.shell.main -o bin/dms-blood
blood build dms.greeter.main -o bin/dms-greeter-blood

# Shell CLI, live preview window, and 1280x720 PNG visual audit
./bin/dms-blood doctor
./bin/dms-blood --preview
./bin/dms-blood audit /tmp/dms-blood-audit

# Greeter live preview window and 1280x720 PNG visual audit
./bin/dms-greeter-blood --preview --windowed
./bin/dms-greeter-blood --audit /tmp/dms-blood-audit

# Install binaries + /usr/local/bin/dms-blood-session
sudo ./scripts/install.sh
```
