#!/bin/sh
# Install dms-blood, dms-greeter-blood, session wrappers, and Wayland session entry
# side-by-side with dms-rs and Noctalia.
#
# Usage:
#   sudo ./install.sh                    # Install side-by-side (keeps current greetd greeter)
#   sudo ./install.sh --enable-greeter   # Install side-by-side AND switch greetd to dms-greeter-blood
#   sudo ./install.sh --build            # Rebuild binaries before installing
set -eu

ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
PREFIX="${PREFIX:-/usr/local}"
BINDIR="$PREFIX/bin"
SESSIONS_DIR="${SESSIONS_DIR:-/usr/share/wayland-sessions}"
APPS_DIR="${APPS_DIR:-/usr/share/applications}"
GREETD_CFG="${GREETD_CFG:-/etc/greetd/config.toml}"

DO_BUILD=0
ENABLE_GREETER=0
for arg in "$@"; do
    case "$arg" in
        --build) DO_BUILD=1 ;;
        --enable-greeter) ENABLE_GREETER=1 ;;
        -h|--help)
            echo "Usage: sudo $0 [--build] [--enable-greeter]"
            exit 0
            ;;
        *)
            echo "Unknown option: $arg" >&2
            exit 2
            ;;
    esac
done

if [ "$DO_BUILD" -eq 1 ] || [ ! -x "$ROOT/bin/dms-blood" ] || [ ! -x "$ROOT/bin/dms-greeter-blood" ]; then
    export PATH="$HOME/.blood/bin:$PATH"
    cd "$ROOT"
    blood build dms.shell.main -o bin/dms-blood
    blood build dms.greeter.main -o bin/dms-greeter-blood
fi

install -Dm755 "$ROOT/bin/dms-blood" "$BINDIR/dms-blood"
install -Dm755 "$ROOT/bin/dms-greeter-blood" "$BINDIR/dms-greeter-blood"
install -Dm755 "$ROOT/scripts/dms-blood-session" "$BINDIR/dms-blood-session"
install -Dm755 "$ROOT/scripts/dms-greeter-blood-session" "$BINDIR/dms-greeter-blood-session"
install -Dm644 "$ROOT/scripts/niri-dms-blood.desktop" "$SESSIONS_DIR/niri-dms-blood.desktop"
install -Dm644 "$ROOT/scripts/dms-blood.desktop" "$APPS_DIR/dms-blood.desktop"

# Sanity-check installed binaries before touching greetd
"$BINDIR/dms-blood" --version >/dev/null
"$BINDIR/dms-greeter-blood" --version >/dev/null

echo "Installed side-by-side with dms-rs and Noctalia:"
echo "  $BINDIR/dms-blood"
echo "  $BINDIR/dms-greeter-blood"
echo "  $BINDIR/dms-blood-session"
echo "  $BINDIR/dms-greeter-blood-session"
echo "  $SESSIONS_DIR/niri-dms-blood.desktop"

if [ "$ENABLE_GREETER" -eq 1 ]; then
    if [ ! -f /etc/dms-greeter/niri.kdl ]; then
        echo "ERROR: /etc/dms-greeter/niri.kdl not found; refusing to modify $GREETD_CFG" >&2
        exit 1
    fi
    if ! grep -q "numlock" /etc/dms-greeter/niri.kdl; then
        printf '\ninput {\n    keyboard {\n        numlock\n    }\n}\n' >> /etc/dms-greeter/niri.kdl
    fi
    if ! grep -q "background-color" /etc/dms-greeter/niri.kdl; then
        sed -i '/^layout {/a\    background-color "#000000"' /etc/dms-greeter/niri.kdl
    fi
    niri validate -c /etc/dms-greeter/niri.kdl >/dev/null
    if [ -f "$GREETD_CFG" ] && [ ! -f "${GREETD_CFG}.dms-rs.bak" ]; then
        cp -p "$GREETD_CFG" "${GREETD_CFG}.dms-rs.bak"
    fi
    cat > "$GREETD_CFG" <<'EOF'
[terminal]
vt = 1

[default_session]
command = "/usr/local/bin/dms-greeter-blood-session"
user = "greeter"
EOF
    chmod 644 "$GREETD_CFG"
    echo ""
    echo "Switched $GREETD_CFG -> /usr/local/bin/dms-greeter-blood-session"
    echo "Backup saved at ${GREETD_CFG}.dms-rs.bak (Rust dms-greeter remains intact at $BINDIR/dms-greeter)."
fi
