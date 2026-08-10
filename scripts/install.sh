#!/usr/bin/env bash
#
# xui-traffic-reporter installer for Debian / Ubuntu (systemd).
#
# Idempotent: safe to re-run. It NEVER overwrites an existing
# /etc/xui-traffic-reporter/config.json. It installs the compiled binary, the
# dedicated low-privilege service user, the config/data directories with the
# required permissions (config 0600, dirs 0750) and the hardened systemd unit
# and Asia/Shanghai 08:00 Persistent timer, then daemon-reload.
#
# SAFETY: fresh placeholder configs remain disabled and never run formally.
# An already-prepared existing config is enabled only after placeholder,
# ownership/mode, traversability, and service-user validation checks pass.
#
# Usage:
#   sudo ./scripts/install.sh [--binary PATH] [--install-deps] [--skip-build]
#                             [--enable-timer] [--uninstall] [--purge-data]
#   ./scripts/install.sh --self-test
#
#   --binary PATH     install this prebuilt binary instead of building from
#                     source. Shared libraries are checked with `ldd`.
#   --install-deps    install missing build dependencies via apt-get.
#   --skip-build      do not build; use $PROJECT_ROOT/build/xui_traffic_reporter
#                     if present (fail otherwise).
#   --enable-timer    EXPLICIT opt-in to enable the daily timer now. Refuses to
#                     enable while the config is missing, still contains
#                     placeholder markers, or is not owned by xui-reporter with
#                     mode exactly 0600; runs --validate-config as xui-reporter
#                     first. Default: timer state left untouched.
#   --uninstall       disable+stop the timer, remove the units and the binary,
#                     then daemon-reload. Keeps /etc config and /var/lib data.
#   --purge-data      ONLY valid with --uninstall; also delete /var/lib data
#                     after a confirmation (config is still kept).
#   --self-test       run internal pure-function checks; needs no root and
#                     never touches the host (enumerates the shipped example
#                     config markers and the 0600/ownership predicate).
#
# This script changes the host (system user, directories, units, optional
# timer); run it only on the target Debian VPS as root.

set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd -- "${SCRIPT_DIR}/.." && pwd)"

SERVICE_USER="xui-reporter"
CONFIG_DIR="/etc/xui-traffic-reporter"
CONFIG_FILE="${CONFIG_DIR}/config.json"
DATA_DIR="/var/lib/xui-traffic-reporter"
BIN_PATH="/usr/local/bin/xui-traffic-reporter"
UNIT_SERVICE="xui-traffic-reporter.service"
UNIT_TIMER="xui-traffic-reporter.timer"
SERVICE_SRC="${PROJECT_ROOT}/packaging/systemd/${UNIT_SERVICE}"
TIMER_SRC="${PROJECT_ROOT}/packaging/systemd/${UNIT_TIMER}"
EXAMPLE_CONFIG="${PROJECT_ROOT}/config/config.example.json"

# Known placeholder markers. A config still containing any of these is not ready
# to drive a daily timer (it has no real credentials). example.com / example.org
# are reserved TLDs and can never be real deployment hosts. The
# REPLACE_WITH_REAL_[A-Z0-9_]+ alternation covers every marker actually shipped
# in config/config.example.json (BOT_TOKEN, CHAT_ID, PASSWORD) and any future
# REPLACE_WITH_REAL_* variant; --self-test enumerates all REPLACE_/CHANGE_
# tokens from the example and asserts each is covered.
PLACEHOLDER_PATTERN='REPLACE_ME|REPLACE_WITH_REAL_[A-Z0-9_]+|CHANGE_ME|example\.(com|org)'

BINARY=""
INSTALL_DEPS=0
SKIP_BUILD=0
UNINSTALL=0
PURGE_DATA=0
ENABLE_TIMER=0
SELF_TEST=0

usage() {
    cat <<'EOF'
Usage:
  sudo ./scripts/install.sh [--binary PATH] [--install-deps] [--skip-build]
                            [--enable-timer] [--uninstall] [--purge-data]
  ./scripts/install.sh --self-test

  --binary PATH     install this prebuilt binary instead of building from
                    source (must be a dynamic ELF; shared libs checked with ldd).
  --install-deps    install missing build dependencies via apt-get.
  --skip-build      use $PROJECT_ROOT/build/xui_traffic_reporter (fail if absent).
  --enable-timer    EXPLICIT opt-in: require a placeholder-free config owned by
                    xui-reporter with mode 0600, validate as xui-reporter, then
                    `systemctl enable --now`. Default never changes the timer.
  --uninstall       disable+stop the timer, remove units and binary, daemon-reload.
  --purge-data      only with --uninstall; also delete /var/lib data (confirm).
  --self-test       pure-function checks; no root, no host changes.
EOF
}

info()  { printf 'install: %s\n' "$*"; }
warn()  { printf 'install: WARN: %s\n' "$*" >&2; }
die()   { printf 'install: ERROR: %s\n' "$*" >&2; exit 1; }

require_root() {
    [ "$(id -u)" -eq 0 ] || die "must run as root (try: sudo $0)"
}

require_systemd() {
    command -v systemctl >/dev/null 2>&1 || die "systemctl not found; this installer targets systemd Debian/Ubuntu hosts"
}

# --- pure helpers (no host side effects; covered by --self-test) -------------

config_has_placeholders() {
    [ -f "$1" ] || return 1
    grep -qE "$PLACEHOLDER_PATTERN" "$1" 2>/dev/null
}

found_placeholders() {
    grep -oE "$PLACEHOLDER_PATTERN" "$1" 2>/dev/null | sort -u | tr '\n' ' '
}

# Pure predicates: config is exactly readable by the service identity, while
# its directory must be root:xui-reporter 0750 so the service can traverse it.
config_mode_owner_ok() { [ "$1" = "600" ] && [ "$2" = "$SERVICE_USER" ]; }
config_dir_mode_owner_group_ok() {
    [ "$1" = "750" ] && [ "$2" = "root" ] && [ "$3" = "$SERVICE_USER" ]
}

config_permissions_safe() {
    # GNU stat (Debian) reports the octal mode and user name. Anything other
    # than exact 0600 owned by the service user is refused.
    [ -f "$CONFIG_FILE" ] || return 1
    local mode owner
    mode="$(stat -c '%a' "$CONFIG_FILE" 2>/dev/null || printf '?')"
    owner="$(stat -c '%U' "$CONFIG_FILE" 2>/dev/null || printf '?')"
    config_mode_owner_ok "$mode" "$owner"
}

run_self_test() {
    local fails=0 tmp
    tmp="$(mktemp -d)"
    trap 'rm -rf "$tmp"' EXIT

    printf '%s\n' '{"telegram":{"bot_token":"REPLACE_WITH_REAL_BOT_TOKEN"}}' > "$tmp/dirty.json"
    if config_has_placeholders "$tmp/dirty.json"; then
        info "self-test OK: placeholder config detected"
    else
        warn "self-test FAIL: placeholder config NOT detected"
        fails=$((fails + 1))
    fi

    printf '%s\n' '{"telegram":{"chat_id":"-1001002003004005"},"servers":[{"id":"s1","base_url":"https://panel.internal/","username":"reporter","password":"secret123"}]}' > "$tmp/clean.json"
    if config_has_placeholders "$tmp/clean.json"; then
        warn "self-test FAIL: clean config flagged ($(found_placeholders "$tmp/clean.json"))"
        fails=$((fails + 1))
    else
        info "self-test OK: clean config not flagged"
    fi

    printf '%s\n' '{"base_url":"https://vps-hk-01.example.com/panel/"}' > "$tmp/dot.json"
    if config_has_placeholders "$tmp/dot.json"; then
        info "self-test OK: reserved-TLD host detected"
    else
        warn "self-test FAIL: reserved-TLD host NOT detected"
        fails=$((fails + 1))
    fi

    printf '%s\n' '{"servers":[{"id":"s1","password":"REPLACE_WITH_REAL_PASSWORD","username":"u"}]}' > "$tmp/pass.json"
    if config_has_placeholders "$tmp/pass.json"; then
        info "self-test OK: password placeholder detected"
    else
        warn "self-test FAIL: password placeholder NOT detected"
        fails=$((fails + 1))
    fi

    # Enumerate every REPLACE_/CHANGE_ token from the shipped example config and
    # assert each one is covered by PLACEHOLDER_PATTERN. This is the guard that
    # keeps the pattern in sync with config.example.json as it evolves.
    if [ -f "$EXAMPLE_CONFIG" ]; then
        local markers m
        markers="$(grep -oE 'REPLACE_[A-Z0-9_]+|CHANGE_[A-Z0-9_]+' "$EXAMPLE_CONFIG" | sort -u)"
        if [ -z "$markers" ]; then
            warn "self-test FAIL: no REPLACE_/CHANGE_ tokens found in ${EXAMPLE_CONFIG}"
            fails=$((fails + 1))
        fi
        for m in $markers; do
            if printf '%s\n' "$m" | grep -qE "$PLACEHOLDER_PATTERN"; then
                info "self-test OK: example marker '$m' covered by PLACEHOLDER_PATTERN"
            else
                warn "self-test FAIL: example marker '$m' NOT covered by PLACEHOLDER_PATTERN"
                fails=$((fails + 1))
            fi
        done
    else
        warn "self-test FAIL: example config not found at ${EXAMPLE_CONFIG}"
        fails=$((fails + 1))
    fi

    if grep -qE "$PLACEHOLDER_PATTERN" "$tmp/dirty.json" 2>/dev/null; then
        info "self-test OK: PLACEHOLDER_PATTERN is a valid ERE"
    else
        warn "self-test FAIL: PLACEHOLDER_PATTERN invalid"
        fails=$((fails + 1))
    fi

    # Pure permission predicate: accept only exact 0600 owned by the service user.
    if config_mode_owner_ok "600" "$SERVICE_USER"; then
        info "self-test OK: mode/owner predicate accepts 0600 + ${SERVICE_USER}"
    else
        warn "self-test FAIL: predicate rejected 0600 + ${SERVICE_USER}"
        fails=$((fails + 1))
    fi
    for bad in 660 644 640 664 666 6000 700; do
        if config_mode_owner_ok "$bad" "$SERVICE_USER"; then
            warn "self-test FAIL: predicate accepted insecure mode $bad"
            fails=$((fails + 1))
        else
            info "self-test OK: predicate rejects mode $bad"
        fi
    done
    if config_mode_owner_ok "600" "root"; then
        warn "self-test FAIL: predicate accepted wrong owner (root)"
        fails=$((fails + 1))
    else
        info "self-test OK: predicate rejects wrong owner"
    fi
    if config_dir_mode_owner_group_ok "750" "root" "$SERVICE_USER"; then
        info "self-test OK: config directory predicate accepts root:${SERVICE_USER} 0750"
    else
        warn "self-test FAIL: config directory predicate rejected intended ownership"
        fails=$((fails + 1))
    fi
    if config_dir_mode_owner_group_ok "750" "root" "root" || config_dir_mode_owner_group_ok "755" "root" "$SERVICE_USER"; then
        warn "self-test FAIL: config directory predicate accepted inaccessible or overbroad directory"
        fails=$((fails + 1))
    else
        info "self-test OK: config directory predicate rejects wrong group/mode"
    fi

    if [ "$fails" -eq 0 ]; then
        info "self-test: all checks passed"
        exit 0
    fi
    die "self-test failed: ${fails} check(s)"
}

# --- option parsing ----------------------------------------------------------

while [ $# -gt 0 ]; do
    case "$1" in
        --binary)
            [ $# -ge 2 ] || die "--binary requires a path"
            BINARY="$2"
            shift 2
            ;;
        --install-deps)
            INSTALL_DEPS=1
            shift
            ;;
        --skip-build)
            SKIP_BUILD=1
            shift
            ;;
        --enable-timer)
            ENABLE_TIMER=1
            shift
            ;;
        --self-test)
            SELF_TEST=1
            shift
            ;;
        --uninstall)
            UNINSTALL=1
            shift
            ;;
        --purge-data)
            PURGE_DATA=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            die "unknown option: $1 (see --help)"
            ;;
    esac
done

if [ "$PURGE_DATA" -eq 1 ] && [ "$UNINSTALL" -eq 0 ]; then
    die "--purge-data only makes sense together with --uninstall (it deletes /var/lib/xui-traffic-reporter)"
fi

# --- dependency handling -----------------------------------------------------

# Missing build dependencies are collected into the MISSING_PKGS array as apt
# package names. Avoids mapfile/readarray so it also runs on macOS bash 3.2.
MISSING_PKGS=()

collect_missing_pkgs() {
    MISSING_PKGS=()
    command -v cmake      >/dev/null 2>&1 || MISSING_PKGS+=("cmake")
    command -v pkg-config >/dev/null 2>&1 || MISSING_PKGS+=("pkg-config")
    command -v g++        >/dev/null 2>&1 || MISSING_PKGS+=("g++")
    pkg-config --exists libcurl 2>/dev/null || MISSING_PKGS+=("libcurl4-openssl-dev")
    pkg-config --exists sqlite3  2>/dev/null || MISSING_PKGS+=("libsqlite3-dev")
    if [ ! -f /usr/include/nlohmann/json.hpp ] && [ ! -f /usr/local/include/nlohmann/json.hpp ]; then
        MISSING_PKGS+=("nlohmann-json3-dev")
    fi
}

ensure_deps() {
    collect_missing_pkgs
    if [ ${#MISSING_PKGS[@]} -eq 0 ]; then
        info "build dependencies present"
        return 0
    fi
    local joined
    joined="$(printf '%s ' "${MISSING_PKGS[@]}")"
    warn "missing build dependencies: ${joined}"
    if [ "$INSTALL_DEPS" -eq 1 ]; then
        command -v apt-get >/dev/null 2>&1 || die "--install-deps requires apt-get (Debian/Ubuntu)"
        info "running: apt-get update && apt-get install -y ${joined}"
        apt-get update
        apt-get install -y "${MISSING_PKGS[@]}"
        collect_missing_pkgs
        [ ${#MISSING_PKGS[@]} -eq 0 ] || die "dependencies still missing after install: ${MISSING_PKGS[*]}"
        return 0
    fi
    die "install with --install-deps to install them: apt-get install -y ${joined}"
}

# --- build or binary ---------------------------------------------------------

check_binary_runtime_libs() {
    # CMake links the SHARED system libcurl / libsqlite3 by default (Debian
    # runtime packages libcurl4 / libsqlite3-0, plus libssl3 and the C++
    # runtime). A binary built on another host may reference sonames not present
    # here; ldd surfaces them as "not found". This check exists so --binary
    # fails fast with an actionable message instead of mysteriously at runtime.
    # ldd on a valid dynamic ELF exits 0 (even with "not found" libs); on a
    # non-ELF / static file it exits non-zero, so that is treated as fatal too.
    if ! command -v ldd >/dev/null 2>&1; then
        warn "ldd not available; cannot verify shared-library deps of the prebuilt binary"
        warn "ensure the runtime packages are installed: libcurl4 libsqlite3-0 libssl3 libstdc++6"
        return 0
    fi
    local out
    out="$(ldd "$BINARY" 2>&1 || true)"
    if ! ldd "$BINARY" >/dev/null 2>&1; then
        die "not a dynamic executable (ldd failed): $BINARY"
    fi
    if printf '%s\n' "$out" | grep -qi 'not found'; then
        die "prebuilt binary has missing shared libraries:
$(printf '%s\n' "$out" | grep -i 'not found')
  install the runtime packages, e.g.:
    apt-get install -y libcurl4 libsqlite3-0 libssl3 libstdc++6"
    fi
    info "prebuilt binary shared-library check OK (ldd)"
}

ensure_binary() {
    if [ -n "$BINARY" ]; then
        [ -f "$BINARY" ] && [ -x "$BINARY" ] || die "--binary path is not an executable file: $BINARY"
        info "using prebuilt binary: $BINARY"
        check_binary_runtime_libs
        return 0
    fi
    if [ "$SKIP_BUILD" -eq 1 ]; then
        if [ -f "${PROJECT_ROOT}/build/xui_traffic_reporter" ] && [ -x "${PROJECT_ROOT}/build/xui_traffic_reporter" ]; then
            BINARY="${PROJECT_ROOT}/build/xui_traffic_reporter"
            info "using existing build: ${BINARY}"
            return 0
        fi
        die "--skip-build given but no built binary at ${PROJECT_ROOT}/build/xui_traffic_reporter (run 'cmake --build build' first, or drop --skip-build)"
    fi
    ensure_deps
    info "building from source (Release) into ${PROJECT_ROOT}/build"
    cmake -S "$PROJECT_ROOT" -B "${PROJECT_ROOT}/build" -DCMAKE_BUILD_TYPE=Release
    cmake --build "${PROJECT_ROOT}/build" --parallel
    BINARY="${PROJECT_ROOT}/build/xui_traffic_reporter"
    [ -x "$BINARY" ] || die "build did not produce ${BINARY}"
    info "built ${BINARY}"
}

# --- service user ------------------------------------------------------------

ensure_user() {
    if getent passwd "$SERVICE_USER" >/dev/null 2>&1; then
        info "user ${SERVICE_USER} already exists"
        return 0
    fi
    info "creating system user ${SERVICE_USER}"
    useradd --system --no-create-home --home-dir /nonexistent \
            --shell /usr/sbin/nologin "$SERVICE_USER"
}

# --- directories and config --------------------------------------------------

ensure_dirs() {
    install -d -o root -g root -m 0755 /usr/local/bin
    install -d -o root -g "$SERVICE_USER" -m 0750 "$CONFIG_DIR"
    chown root:"$SERVICE_USER" "$CONFIG_DIR"
    chmod 0750 "$CONFIG_DIR"
    install -d -o "$SERVICE_USER" -g "$SERVICE_USER" -m 0750 "$DATA_DIR"
    info "directories ready: ${CONFIG_DIR} (0750 root:xui-reporter), ${DATA_DIR} (0750 xui-reporter)"
}

install_config() {
    [ -f "$EXAMPLE_CONFIG" ] || die "example config not found: ${EXAMPLE_CONFIG}"
    if [ -f "$CONFIG_FILE" ]; then
        warn "existing ${CONFIG_FILE} kept (never overwritten)"
        local mode
        mode="$(stat -c '%a' "$CONFIG_FILE" 2>/dev/null || printf '?')"
        if [ "$mode" != "600" ]; then
            warn "config permissions are ${mode}, expected 0600; run:"
            warn "  chown ${SERVICE_USER}:${SERVICE_USER} ${CONFIG_FILE} && chmod 600 ${CONFIG_FILE}"
        fi
        return 0
    fi
    install -o "$SERVICE_USER" -g "$SERVICE_USER" -m 0600 \
        "$EXAMPLE_CONFIG" "$CONFIG_FILE"
    info "created ${CONFIG_FILE} from the example (0600, owned by ${SERVICE_USER})"
    warn "EDIT ${CONFIG_FILE} and fill in real secrets (bot_token, chat_id, per-server password) before enabling the timer"
    warn "the timer stays DISABLED until you run with --enable-timer (or enable it manually)"
}

# --- config validation as the run user ---------------------------------------

validate_config_as_user() {
    [ -f "$CONFIG_FILE" ] || die "cannot validate: ${CONFIG_FILE} does not exist"
    info "running --validate-config as ${SERVICE_USER} (also proves the run user can read the config)..."
    if command -v runuser >/dev/null 2>&1; then
        runuser -u "$SERVICE_USER" -- "$BIN_PATH" --config "$CONFIG_FILE" --validate-config
    else
        su -s /bin/sh "$SERVICE_USER" -c "$BIN_PATH --config $CONFIG_FILE --validate-config"
    fi
}

# --- units -------------------------------------------------------------------

enable_timer() {
    [ -f "$CONFIG_FILE" ] || die "refusing to enable the timer: ${CONFIG_FILE} does not exist"
    if config_has_placeholders "$CONFIG_FILE"; then
        local markers
        markers="$(found_placeholders "$CONFIG_FILE")"
        die "refusing to enable the timer: ${CONFIG_FILE} still contains placeholder markers: ${markers}"
    fi
    if ! config_permissions_safe; then
        local mode owner
        mode="$(stat -c '%a' "$CONFIG_FILE" 2>/dev/null || printf '?')"
        owner="$(stat -c '%U' "$CONFIG_FILE" 2>/dev/null || printf '?')"
        die "refusing to enable the timer: ${CONFIG_FILE} must be owned by ${SERVICE_USER} with mode exactly 0600 (got owner=${owner} mode=${mode}); run: chown ${SERVICE_USER}:${SERVICE_USER} ${CONFIG_FILE} && chmod 600 ${CONFIG_FILE}"
    fi
    validate_config_as_user || die "refusing to enable the timer: --validate-config as ${SERVICE_USER} failed"
    info "enabling ${UNIT_TIMER} (config validated, no placeholders, mode 0600)..."
    systemctl enable --now "$UNIT_TIMER"
    info "timer enabled; next run:"
    systemctl list-timers --no-pager "$UNIT_TIMER" | sed -n '1,3p' || true
}

verify_units() {
    # Best-effort, read-only verification of the installed units and the
    # timezone-qualified calendar expression. Never mutates the host; failures
    # are surfaced as warnings so an operator sees systemd < 240 issues early.
    if ! command -v systemd-analyze >/dev/null 2>&1; then
        info "systemd-analyze not available; skipping unit/timezone verification"
        return 0
    fi
    info "running systemd-analyze verify on the installed units (read-only)..."
    systemd-analyze verify \
        "/etc/systemd/system/${UNIT_SERVICE}" "/etc/systemd/system/${UNIT_TIMER}" \
        || warn "systemd-analyze verify reported problems (see output above)"
    if systemd-analyze calendar '*-*-* 08:00:00 Asia/Shanghai' >/dev/null 2>&1; then
        info "systemd supports the timezone-qualified OnCalendar (systemd >= 240)"
    else
        warn "systemd does NOT support the timezone-qualified OnCalendar (systemd < 240)"
        warn "apply the explicit fallback: sudo timedatectl set-timezone Asia/Shanghai, then use the unqualified OnCalendar and optional Environment=TZ=Asia/Shanghai (README section 16)"
    fi
}

maybe_enable_ready_existing_config() {
    if [ "$ENABLE_TIMER" -eq 1 ]; then enable_timer; return; fi
    if [ -f "$CONFIG_FILE" ] && ! config_has_placeholders "$CONFIG_FILE" && config_permissions_safe; then
        info "existing prepared config detected; validating before automatic timer enable"
        if validate_config_as_user; then
            info "existing config is ready; enabling ${UNIT_TIMER}"
            systemctl enable --now "$UNIT_TIMER"
            return
        fi
        warn "existing config validation failed; timer remains unchanged"
    fi
}

install_units() {
    [ -f "$SERVICE_SRC" ] || die "service unit not found: ${SERVICE_SRC}"
    [ -f "$TIMER_SRC" ] || die "timer unit not found: ${TIMER_SRC}"
    install -o root -g root -m 0644 "$SERVICE_SRC" "/etc/systemd/system/${UNIT_SERVICE}"
    install -o root -g root -m 0644 "$TIMER_SRC" "/etc/systemd/system/${UNIT_TIMER}"
    systemctl daemon-reload
    verify_units
    info "installed units to /etc/systemd/system and ran daemon-reload"
    maybe_enable_ready_existing_config
    if [ "$ENABLE_TIMER" -eq 0 ]; then
        local timer_state
        timer_state="$(systemctl is-enabled "$UNIT_TIMER" 2>/dev/null || echo disabled)"
        info "timer ${UNIT_TIMER} current state: ${timer_state} (the default install never changes it)"
        case "$timer_state" in
            enabled|enabled-runtime)
                info "timer already enabled from a previous run; it will fire at the next 08:00 Asia/Shanghai"
                ;;
            static)
                info "timer is statically enabled; it will fire at the next 08:00 Asia/Shanghai"
                ;;
            *)
                info "next steps to enable:"
                info "  1) fill in real secrets in ${CONFIG_FILE}"
                info "     (bot_token, chat_id, and each server's password)"
                info "  2) fix ownership/mode if needed:"
                info "     chown ${SERVICE_USER}:${SERVICE_USER} ${CONFIG_FILE} && chmod 600 ${CONFIG_FILE}"
                info "  3) validate as the run user:"
                info "     sudo -u ${SERVICE_USER} ${BIN_PATH} --config ${CONFIG_FILE} --validate-config"
                info "  4) enable the daily timer explicitly (recommended):"
                info "     sudo ${SCRIPT_DIR}/install.sh --enable-timer"
                info "     (re-validates as ${SERVICE_USER}, rejects placeholders and insecure permissions, then enable --now)"
                info "     or manually: sudo systemctl enable --now ${UNIT_TIMER}"
                ;;
        esac
    fi
}

# --- uninstall ---------------------------------------------------------------

uninstall() {
    require_systemd
    systemctl disable --now "$UNIT_TIMER" 2>/dev/null || true
    rm -f "/etc/systemd/system/${UNIT_SERVICE}" "/etc/systemd/system/${UNIT_TIMER}"
    rm -f "/etc/systemd/system/timers.target.wants/${UNIT_TIMER}" \
          "/etc/systemd/system/multi-user.target.wants/${UNIT_SERVICE}"
    systemctl daemon-reload 2>/dev/null || true
    if [ -f "$BIN_PATH" ]; then
        rm -f "$BIN_PATH"
        info "removed ${BIN_PATH}"
    else
        info "binary already absent"
    fi
    info "config kept at ${CONFIG_FILE}"
    if [ "$PURGE_DATA" -eq 1 ]; then
        if [ -d "$DATA_DIR" ]; then
            printf 'About to DELETE %s (all daily snapshots). Continue? [y/N] ' "$DATA_DIR" >&2
            read -r answer || true
            case "$answer" in
                y|Y|yes)
                    rm -rf "$DATA_DIR"
                    info "removed ${DATA_DIR}"
                    ;;
                *)
                    warn "not deleting ${DATA_DIR}; leaving it in place"
                    ;;
            esac
        fi
    else
        info "data kept at ${DATA_DIR}"
    fi
    info "systemd user ${SERVICE_USER} and ${CONFIG_FILE} left untouched"
    info "uninstall complete"
}

# --- main --------------------------------------------------------------------

if [ "$SELF_TEST" -eq 1 ]; then
    run_self_test
fi

if [ "$UNINSTALL" -eq 1 ]; then
    require_root
    require_systemd
    uninstall
    exit 0
fi

require_root
require_systemd
ensure_binary
ensure_user
ensure_dirs
install_config
[ -x "$BINARY" ] || die "no usable binary was produced or provided (see earlier errors)"
install -o root -g root -m 0755 "$BINARY" "$BIN_PATH"
install_units
info "done. Validate manually with: ${BIN_PATH} --config ${CONFIG_FILE} --validate-config"
info "first smoke test (no sends): ${BIN_PATH} --config ${CONFIG_FILE} --dry-run"
