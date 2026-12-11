#!/usr/bin/env bash
# Live A/B GPU stack switcher for iPhone X (d221) over adb root.
# Switches non-destructively (via bind mounts, without modifying /vendor) between:
#   - asahi  : Orchard/LOI powervr.ko + loi-mesa-a11 (GLES 3.2)
#   - xdroid : martepato/x-droid powervr-t8015.ko (apple_enable=1) + xdroid Mesa (GLES 3.0)
#
# Usage:
#   ./ab-switch.sh xdroid
#   ./ab-switch.sh asahi
#   ./ab-switch.sh status
#
# Optional env vars:
#   ADB="adb -s <serial>"   Specify target adb device
#   XD_MOD_ARGS="..."       Extra insmod params for powervr-t8015.ko (default: "apple_enable=1")

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ADB_BIN="${ADB:-adb}"
XD_MOD_ARGS="${XD_MOD_ARGS:-apple_enable=1}"

XD_KO="${SCRIPT_DIR}/powervr-t8015.ko"
XD_LIBS="${SCRIPT_DIR}/libs"
ASAHI_KO_HOST="${SCRIPT_DIR}/../kernel/artifacts/ramdisk-modules/powervr.ko"

STAGE_DIR="/data/local/tmp/xdroid-gpu"

VENDOR_TARGETS=(
    "/vendor/lib64/libgallium_dri.so"
    "/vendor/lib64/egl/libEGL_mesa.so"
    "/vendor/lib64/egl/libGLESv1_CM_mesa.so"
    "/vendor/lib64/egl/libGLESv2_mesa.so"
)

adb_cmd() {
    # shellcheck disable=SC2086
    $ADB_BIN "$@"
}

adb_sh() {
    adb_cmd shell "$@"
}

ensure_root() {
    adb_cmd wait-for-device
    adb_cmd root >/dev/null 2>&1 || true
    adb_cmd wait-for-device
    local uid
    uid="$(adb_sh 'id -u' | tr -d '\r\n')"
    if [[ "$uid" != "0" ]]; then
        echo "ERROR: adb root failed (uid=${uid})" >&2
        exit 1
    fi
}

stage_files() {
    for f in \
        "$XD_KO" \
        "$XD_LIBS/libgallium_dri.so" \
        "$XD_LIBS/libEGL_xdroid.so" \
        "$XD_LIBS/libGLESv1_CM_xdroid.so" \
        "$XD_LIBS/libGLESv2_xdroid.so"; do
        if [[ ! -f "$f" ]]; then
            echo "ERROR: missing required artifact: $f" >&2
            exit 1
        fi
    done

    adb_sh "mkdir -p '$STAGE_DIR'"
    adb_cmd push "$XD_KO" "$STAGE_DIR/powervr-t8015.ko" >/dev/null
    adb_cmd push "$XD_LIBS/libgallium_dri.so" "$STAGE_DIR/libgallium_dri.so" >/dev/null
    adb_cmd push "$XD_LIBS/libEGL_xdroid.so" "$STAGE_DIR/libEGL_xdroid.so" >/dev/null
    adb_cmd push "$XD_LIBS/libGLESv1_CM_xdroid.so" "$STAGE_DIR/libGLESv1_CM_xdroid.so" >/dev/null
    adb_cmd push "$XD_LIBS/libGLESv2_xdroid.so" "$STAGE_DIR/libGLESv2_xdroid.so" >/dev/null

    if [[ -f "$ASAHI_KO_HOST" ]]; then
        adb_cmd push "$ASAHI_KO_HOST" "$STAGE_DIR/powervr.ko" >/dev/null
    fi

    # Match vendor HAL permissions and SELinux label so SurfaceFlinger/apps can dlopen cleanly.
    adb_sh "chmod 0644 '$STAGE_DIR'/*.so '$STAGE_DIR'/*.ko; \
        chcon --reference=/vendor/lib64/libgallium_dri.so '$STAGE_DIR'/libgallium_dri.so 2>/dev/null || \
        chcon u:object_r:same_process_hal_file:s0 '$STAGE_DIR'/libgallium_dri.so 2>/dev/null || true; \
        for s in libEGL_xdroid.so libGLESv1_CM_xdroid.so libGLESv2_xdroid.so; do \
            chcon --reference=/vendor/lib64/egl/libEGL_mesa.so '$STAGE_DIR'/\$s 2>/dev/null || \
            chcon u:object_r:same_process_hal_file:s0 '$STAGE_DIR'/\$s 2>/dev/null || true; \
        done"
}

stop_graphics() {
    echo "Stopping Android framework and SurfaceFlinger..."
    adb_sh 'stop; stop surfaceflinger; stop bootanim 2>/dev/null || true'
    # Wait up to 8 seconds for processes holding /dev/dri/renderD* to exit.
    adb_sh '
        for i in $(seq 1 16); do
            busy=0
            for fd in /proc/[0-9]*/fd/*; do
                tgt=$(readlink "$fd" 2>/dev/null || true)
                case "$tgt" in
                    /dev/dri/renderD*)
                        busy=1
                        break
                        ;;
                esac
            done
            [ "$busy" -eq 0 ] && break
            sleep 0.5
        done
    '
}

unload_gpu_modules() {
    echo "Unloading active GPU kernel module(s)..."
    adb_sh '
        for mod in powervr_t8015 powervr; do
            if grep -q "^${mod} " /proc/modules; then
                for attempt in 1 2 3 4 5; do
                    if rmmod "$mod" 2>/dev/null; then
                        echo "  unloaded $mod"
                        break
                    fi
                    sleep 0.5
                done
                if grep -q "^${mod} " /proc/modules; then
                    echo "ERROR: failed to unload $mod (still in use):" >&2
                    grep "^${mod} " /proc/modules >&2
                    exit 1
                fi
            fi
        done
    '
}

unmount_bind_libs() {
    adb_sh '
        for target in \
            /vendor/lib64/libgallium_dri.so \
            /vendor/lib64/egl/libEGL_mesa.so \
            /vendor/lib64/egl/libGLESv1_CM_mesa.so \
            /vendor/lib64/egl/libGLESv2_mesa.so; do
            while grep -q " ${target} " /proc/mounts; do
                umount "$target"
            done
        done
    '
}

mount_xdroid_libs() {
    echo "Bind-mounting xdroid Mesa libraries over /vendor/lib64/{,egl/}..."
    # Note: Android EGL loader uses ro.hardware.egl=mesa -> lib{EGL,GLESv1_CM,GLESv2}_mesa.so.
    # The xdroid libs carry matching SONAMEs (libEGL.so, libGLESv1_CM.so, libGLESv2.so) and
    # NEEDED=libgallium_dri.so, so bind-mounting them onto the *_mesa.so paths works cleanly.
    adb_sh "
        mount --bind '$STAGE_DIR/libgallium_dri.so' /vendor/lib64/libgallium_dri.so
        mount --bind '$STAGE_DIR/libEGL_xdroid.so' /vendor/lib64/egl/libEGL_mesa.so
        mount --bind '$STAGE_DIR/libGLESv1_CM_xdroid.so' /vendor/lib64/egl/libGLESv1_CM_mesa.so
        mount --bind '$STAGE_DIR/libGLESv2_xdroid.so' /vendor/lib64/egl/libGLESv2_mesa.so
    "
}

start_graphics() {
    echo "Starting SurfaceFlinger and Android framework..."
    adb_sh 'start surfaceflinger; start'
    sleep 4
}

show_status() {
    echo "=== Kernel GPU modules ==="
    adb_sh 'grep -E "^(powervr|powervr_t8015) " /proc/modules || echo "(none loaded)"'
    echo "=== /dev/dri ==="
    adb_sh 'ls -la /dev/dri 2>/dev/null || echo "(no /dev/dri)"'
    echo "=== Active Mesa bind mounts ==="
    adb_sh 'grep -E "libgallium_dri|libEGL_mesa|libGLESv" /proc/mounts || echo "(none - stock /vendor loi-mesa-a11 active)"'
    echo "=== SurfaceFlinger GLES ==="
    adb_sh 'dumpsys SurfaceFlinger 2>/dev/null | grep -E "^GLES:|RenderEngine" | head -n 6 || echo "(SurfaceFlinger not ready)"'
}

switch_to_xdroid() {
    ensure_root
    echo "Staging xdroid GPU stack to ${STAGE_DIR}..."
    stage_files
    stop_graphics
    unload_gpu_modules
    unmount_bind_libs
    mount_xdroid_libs

    echo "Loading powervr-t8015.ko (${XD_MOD_ARGS})..."
    # Ensure dependencies are loaded if needed, then insmod with apple_enable=1.
    adb_sh "insmod '$STAGE_DIR/powervr-t8015.ko' ${XD_MOD_ARGS}"
    adb_sh '
        for i in $(seq 1 20); do
            [ -e /dev/dri/renderD128 ] && break
            sleep 0.25
        done
    '
    start_graphics
    echo "Switched to xdroid stack."
    show_status
    echo "=== Recent GPU dmesg ==="
    adb_sh 'dmesg | grep -iE "powervr|pvr|apple.*gpu|gfx" | tail -n 15'
}

switch_to_asahi() {
    ensure_root
    if [[ -f "$ASAHI_KO_HOST" ]]; then
        adb_sh "mkdir -p '$STAGE_DIR'"
        adb_cmd push "$ASAHI_KO_HOST" "$STAGE_DIR/powervr.ko" >/dev/null
    fi
    stop_graphics
    unload_gpu_modules
    unmount_bind_libs

    echo "Loading powervr.ko (Orchard/LOI asahi stack)..."
    adb_sh "
        for p in \
            /lib/modules/powervr.ko \
            /vendor/lib/modules/powervr.ko \
            /vendor_dlkm/lib/modules/powervr.ko \
            '$STAGE_DIR/powervr.ko'; do
            if [ -f \"\$p\" ]; then
                insmod \"\$p\"
                echo \"  loaded \$p\"
                exit 0
            fi
        done
        modprobe powervr
    "
    adb_sh '
        for i in $(seq 1 20); do
            [ -e /dev/dri/renderD128 ] && break
            sleep 0.25
        done
    '
    start_graphics
    echo "Switched to asahi (loi-mesa-a11) stack."
    show_status
    echo "=== Recent GPU dmesg ==="
    adb_sh 'dmesg | grep -iE "powervr|pvr|apple.*gpu|gfx" | tail -n 15'
}

case "${1:-}" in
    xdroid)
        switch_to_xdroid
        ;;
    asahi)
        switch_to_asahi
        ;;
    status)
        ensure_root
        show_status
        ;;
    *)
        echo "Usage: $0 {xdroid|asahi|status}" >&2
        exit 2
        ;;
esac
