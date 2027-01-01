#!/bin/bash
set -euo pipefail
umask 022

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
DAEMON_DIR="$REPO_ROOT/flowtail-daemon"
CLIENT_DIR="$REPO_ROOT/flowtail-client"

OUT_DIR="$REPO_ROOT/dist"
MAINTAINER="FlowTail Maintainers <psushant880@gmail.com>"
VERBOSE=0

# Enable subtle ANSI styling only on interactive terminals when NO_COLOR is unset.
C_RESET=""
C_BOLD=""
C_CYAN=""
C_GREEN=""
C_YELLOW=""
C_RED=""
if [ -t 1 ] && [ -z "${NO_COLOR:-}" ]; then
    C_RESET=$'\033[0m'
    C_BOLD=$'\033[1m'
    C_CYAN=$'\033[36m'
    C_GREEN=$'\033[32m'
fi
if [ -t 2 ] && [ -z "${NO_COLOR:-}" ]; then
    C_YELLOW=$'\033[33m'
    C_RED=$'\033[31m'
fi

log_info() {
    printf '%s==> %s%s\n' "${C_BOLD}${C_CYAN}" "$*" "${C_RESET}"
}

log_field() {
    printf '    %-18s : %s\n' "$1" "$2"
}

log_ok() {
    printf '    %s[OK]%s %s\n' "${C_GREEN}" "${C_RESET}" "$*"
}

log_warn() {
    printf '    %s[WARN]%s %s\n' "${C_YELLOW}" "${C_RESET}" "$*" >&2
}

log_error() {
    printf '    %s[ERROR]%s %s\n' "${C_RED}" "${C_RESET}" "$*" >&2
}

run_step() {
    local log_file="$1"
    shift
    if [ "$VERBOSE" -eq 1 ]; then
        "$@"
    else
        if ! "$@" >"$log_file" 2>&1; then
            log_error "Step failed ($*); full tool output follows:"
            cat "$log_file" >&2
            return 1
        fi
    fi
}

usage() {
    cat <<EOF
Usage: $(basename "$0") [OPTIONS]

Perform a clean Release build and package FlowTail as a validated .deb archive.

Options:
  --output-dir <dir>    Output directory for .deb artifact (default: ${OUT_DIR})
  -v, --verbose         Show full CMake, Ninja, Cargo, and dpkg-deb output
  -h, --help            Show this help message
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --output-dir)
            [ "$#" -ge 2 ] || { log_error "--output-dir requires a value"; exit 1; }
            OUT_DIR="$2"
            shift 2
            ;;
        -v|--verbose)
            VERBOSE=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            log_error "Unknown option '$1'"
            usage >&2
            exit 1
            ;;
    esac
done

VERSION="$(sed -nE 's/.*project[[:space:]]*\("FlowTail"[[:space:]]+VERSION[[:space:]]+([^)[:space:]]+).*/\1/p' "$DAEMON_DIR/CMakeLists.txt" | head -n 1)"
CARGO_VERSION="$(sed -nE '/^\[workspace\.package\]/,/^\[/ s/^[[:space:]]*version[[:space:]]*=[[:space:]]*"([^"]+)".*/\1/p' "$CLIENT_DIR/Cargo.toml" | head -n 1)"

[ -n "$VERSION" ] || { log_error "Could not determine project VERSION from $DAEMON_DIR/CMakeLists.txt"; exit 1; }
[ -n "$CARGO_VERSION" ] || { log_error "Could not determine workspace version from $CLIENT_DIR/Cargo.toml"; exit 1; }
if [ "$VERSION" != "$CARGO_VERSION" ]; then
    log_error "Version mismatch: CMakeLists.txt='$VERSION' vs Cargo.toml='$CARGO_VERSION'"
    exit 1
fi

if [ -d "$REPO_ROOT/.git" ] && command -v git >/dev/null 2>&1; then
    if GIT_TAG="$(git -C "$REPO_ROOT" describe --tags --exact-match 2>/dev/null)"; then
        TAG_VERSION="${GIT_TAG#v}"
        if [ "$TAG_VERSION" != "$VERSION" ]; then
            log_error "Git tag '$GIT_TAG' does not match project version '$VERSION'"
            exit 1
        fi
    fi
fi

ARCH="$(dpkg --print-architecture)"
WORK_DIR="$(mktemp -d)"
trap 'rm -rf "$WORK_DIR"' EXIT

LOG_DIR="$WORK_DIR/logs"
STAGE="$WORK_DIR/debian/flowtail"
mkdir -p "$LOG_DIR" "$STAGE" "$OUT_DIR"
OUT_DIR_ABS="$(cd "$OUT_DIR" && pwd)"

DAEMON_BUILD="$DAEMON_DIR/out/build/linux-release"
TUI_BIN="$CLIENT_DIR/target/release/flowtail-tui"

printf '%sFlowTail Package Builder%s\n' "${C_BOLD}" "${C_RESET}"
printf '========================\n'

# ── [1/6] Building flowtaild ────────────────────────────────────────────────
printf '\n'
log_info "[1/6] Building flowtaild"
run_step "$LOG_DIR/cmake-configure.log" cmake -S "$DAEMON_DIR" --preset linux-release
run_step "$LOG_DIR/cmake-build.log" cmake --build "$DAEMON_BUILD" --target FlowTail --clean-first -j"$(nproc)"
[ -x "$DAEMON_BUILD/app/flowtail/flowtaild" ] || { log_error "flowtaild binary missing at $DAEMON_BUILD/app/flowtail/flowtaild"; exit 1; }
log_field "Build Mode" "Clean Release"
log_field "Version" "$VERSION"
log_field "Architecture" "$ARCH"
log_ok "flowtaild and eBPF objects built"

# ── [2/6] Building flowtail-tui ─────────────────────────────────────────────
printf '\n'
log_info "[2/6] Building flowtail-tui"
build_tui() {
    export PATH="$HOME/.cargo/bin:$PATH"
    cd "$CLIENT_DIR"
    cargo clean --release -p flowtail-tui
    cargo build --release -p flowtail-tui
}
run_step "$LOG_DIR/cargo-build.log" build_tui
[ -x "$TUI_BIN" ] || { log_error "flowtail-tui binary missing at $TUI_BIN"; exit 1; }
log_field "Profile" "Clean Release"
log_ok "flowtail-tui built"

# ── [3/6] Staging package filesystem ────────────────────────────────────────
printf '\n'
log_info "[3/6] Staging package filesystem"
run_step "$LOG_DIR/cmake-install.log" env DESTDIR="$STAGE" cmake --install "$DAEMON_BUILD" --prefix /usr

# Guardrail: ensure gtest/gmock headers or test libraries never enter the package.
if find "$STAGE" \( -path '*/include/*' -o -name '*gtest*' -o -name '*gmock*' \) | grep -q .; then
    log_error "Unexpected test headers or libraries found in staged install tree:"
    find "$STAGE" \( -path '*/include/*' -o -name '*gtest*' -o -name '*gmock*' \) >&2
    exit 1
fi

install -d -m 0755 "$STAGE/usr/bin"
install -m 0755 "$TUI_BIN" "$STAGE/usr/bin/flowtail-tui"

if command -v strip >/dev/null 2>&1; then
    strip --strip-unneeded "$STAGE/usr/bin/flowtaild" "$STAGE/usr/bin/flowtail-tui"
fi

install -d -m 0755 "$STAGE/etc/flowtail"
install -m 0644 "$DAEMON_DIR/scripts/flowtail-config.toml" "$STAGE/etc/flowtail/flowtail-config.toml"
sed -i 's/\r$//' "$STAGE/etc/flowtail/flowtail-config.toml" "$STAGE/usr/lib/systemd/system/flowtaild.service"

# Normalize all staged directory permissions to standard 0755.
find "$STAGE" -type d -exec chmod 0755 {} +
log_field "Staging Layout" "/usr/bin, /usr/lib/flowtail, /usr/lib/systemd/system, /etc/flowtail"
log_ok "Runtime binaries, eBPF objects, systemd unit, and config staged"

# ── [4/6] Resolving shared library dependencies ─────────────────────────────
printf '\n'
log_info "[4/6] Resolving shared library dependencies"
cat > "$WORK_DIR/debian/control" <<'EOF'
Source: flowtail

Package: flowtail
Architecture: any
EOF

SHLIBS_ERR="$LOG_DIR/shlibdeps.err"
SHLIBS_RAW="$(
    cd "$WORK_DIR"
    dpkg-shlibdeps -O debian/flowtail/usr/bin/flowtaild debian/flowtail/usr/bin/flowtail-tui 2>"$SHLIBS_ERR"
)" || {
    cat "$SHLIBS_ERR" >&2
    log_error "dpkg-shlibdeps failed"
    exit 1
}

if [ -s "$SHLIBS_ERR" ]; then
    while IFS= read -r line; do
        log_warn "$line"
    done < "$SHLIBS_ERR"
fi

SHLIBS_DEPS="${SHLIBS_RAW#shlibs:Depends=}"
[ -n "$SHLIBS_DEPS" ] || { log_error "dpkg-shlibdeps returned empty dependency list"; exit 1; }
log_field "Depends" "${SHLIBS_DEPS}, systemd, passwd"
log_ok "Dependencies resolved"

# ── [5/6] Packaging Debian archive ──────────────────────────────────────────
printf '\n'
log_info "[5/6] Packaging Debian archive"
INSTALLED_KB="$(du -sk "$STAGE" | awk '{print $1}')"

install -d -m 0755 "$STAGE/DEBIAN"
install -m 0644 "$SCRIPT_DIR/debian/conffiles" "$STAGE/DEBIAN/conffiles"
install -m 0755 "$SCRIPT_DIR/debian/postinst" "$STAGE/DEBIAN/postinst"
install -m 0755 "$SCRIPT_DIR/debian/prerm" "$STAGE/DEBIAN/prerm"
install -m 0755 "$SCRIPT_DIR/debian/postrm" "$STAGE/DEBIAN/postrm"
sed -i 's/\r$//' "$STAGE/DEBIAN/conffiles" "$STAGE/DEBIAN/postinst" "$STAGE/DEBIAN/prerm" "$STAGE/DEBIAN/postrm"

cat > "$STAGE/DEBIAN/control" <<EOF
Package: flowtail
Version: ${VERSION}
Section: net
Priority: optional
Architecture: ${ARCH}
Maintainer: ${MAINTAINER}
Installed-Size: ${INSTALLED_KB}
Depends: ${SHLIBS_DEPS}, systemd, passwd
Description: eBPF-based Linux network monitoring daemon and terminal UI
 FlowTail monitors kernel-level TCP and UDP network activity by process
 using eBPF, providing per-process attribution, hostname visibility,
 per-user telemetry isolation, and persistent bandwidth history through
 a terminal interface.
EOF
chmod 0644 "$STAGE/DEBIAN/control"

OUT_DEB="$OUT_DIR_ABS/flowtail_${VERSION}_${ARCH}.deb"
run_step "$LOG_DIR/dpkg-deb.log" dpkg-deb --root-owner-group --build "$STAGE" "$OUT_DEB"
log_field "Package" "flowtail (${VERSION}, ${ARCH})"
log_field "Installed Size" "${INSTALLED_KB} KiB"
log_ok "Created $OUT_DEB"

# ── [6/6] Validating package ────────────────────────────────────────────────
printf '\n'
log_info "[6/6] Validating package"
[ -s "$OUT_DEB" ] || { log_error "Output .deb is missing or empty"; exit 1; }

PKG_CONTENTS="$(dpkg-deb -c "$OUT_DEB")"
PKG_INFO="$(dpkg-deb -I "$OUT_DEB")"
PKG_CONFFILES="$(dpkg-deb --info "$OUT_DEB" conffiles)"

for required in \
    "./etc/flowtail/flowtail-config.toml" \
    "./usr/bin/flowtaild" \
    "./usr/bin/flowtail-tui" \
    "./usr/lib/flowtail/packet_monitor.bpf.o" \
    "./usr/lib/flowtail/hostname_capture.bpf.o" \
    "./usr/lib/systemd/system/flowtaild.service" \
    "./usr/share/flowtail/flowtail-config.toml.default"; do
    if ! printf '%s\n' "$PKG_CONTENTS" | grep -qF " ${required}"; then
        log_error "Missing required file in .deb: $required"
        exit 1
    fi
done

if printf '%s\n' "$PKG_CONTENTS" | grep -qE '/include/|libg(test|mock)'; then
    log_error "Unexpected test artifacts detected inside .deb"
    exit 1
fi

if printf '%s\n' "$PKG_CONTENTS" | awk '$1 ~ /^d/ && $1 != "drwxr-xr-x" { print; found=1 } END { exit !found }'; then
    log_error "Non-0755 directory permissions detected inside .deb"
    exit 1
fi

if ! printf '%s\n' "$PKG_CONFFILES" | grep -qx '/etc/flowtail/flowtail-config.toml'; then
    log_error "conffiles missing /etc/flowtail/flowtail-config.toml"
    exit 1
fi

if [ "$VERBOSE" -eq 1 ]; then
    printf '\n--- dpkg-deb -I ---\n%s\n' "$PKG_INFO"
    printf '\n--- dpkg-deb -c ---\n%s\n' "$PKG_CONTENTS"
fi

log_field "Metadata" "VALID"
log_field "Contents" "VALID (7 runtime artifacts, 0 test files)"
log_field "Permissions" "VALID (all directories 0755)"
log_field "Conffiles" "VALID (/etc/flowtail/flowtail-config.toml)"

if command -v lintian >/dev/null 2>&1; then
    if ! lintian "$OUT_DEB" >"$LOG_DIR/lintian.log" 2>&1; then
        while IFS= read -r line; do
            log_warn "$line"
        done < "$LOG_DIR/lintian.log"
    else
        if [ "$VERBOSE" -eq 1 ] && [ -s "$LOG_DIR/lintian.log" ]; then
            cat "$LOG_DIR/lintian.log"
        fi
        log_ok "lintian check passed"
    fi
fi
log_ok "Package validation passed"

PKG_SIZE="$(du -h "$OUT_DEB" | awk '{print $1}')"
printf '\n%s\n' '----------------------------------------'
printf '%sBUILD COMPLETED SUCCESSFULLY%s\n\n' "${C_BOLD}${C_GREEN}" "${C_RESET}"
printf 'Package      : %s\n' "$OUT_DEB"
printf 'Version      : %s\n' "$VERSION"
printf 'Architecture : %s\n' "$ARCH"
printf 'Size         : %s\n' "$PKG_SIZE"
printf '%s\n' '----------------------------------------'
