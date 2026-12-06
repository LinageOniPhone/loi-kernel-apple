#!/bin/sh
# Suspend/resume diagnostics for iPhone X (d22 / d221). Runs on the phone
# (Android `adb shell` as root, or Linux over USB SSH). Read-only unless
# --suspend is given, which writes `freeze` to /sys/power/state once (s2idle).
# Wake with the side button, then run again without --suspend to compare.
#
# Orchard evidence (orchard/devices/*/device.toml [features]):
#   d221: suspend + resume "working" on Linux (s2idle, suspend_stats success=2,
#         side button wakes, brcmfmac and apple-hidspi-ts rebind).
#   d22:  "untested" on Linux. Neither board is verified on Android yet.
set -u

usage() { echo "usage: $0 [--suspend]" >&2; exit 2; }
SUSPEND=0
case "${1:-}" in
  "") ;;
  --suspend) SUSPEND=1 ;;
  *) usage ;;
esac

section() { printf '\n== %s\n' "$1"; }
show() { [ -r "$1" ] && printf '%s: %s\n' "$1" "$(cat "$1" 2>/dev/null)" || printf '%s: (absent)\n' "$1"; }

section board
tr '\0' ' ' </proc/device-tree/compatible 2>/dev/null; echo
uname -r

section "power state"
show /sys/power/state
show /sys/power/mem_sleep
show /sys/power/wakeup_count
show /sys/power/wake_lock
for f in /sys/power/suspend_stats/success /sys/power/suspend_stats/fail \
         /sys/power/suspend_stats/last_failed_dev /sys/power/suspend_stats/last_failed_step \
         /sys/power/suspend_stats/last_hw_sleep /sys/power/suspend_stats/total_hw_sleep; do
  [ -e "$f" ] && show "$f"
done

section "wakeup sources (active_count event_count name)"
for w in /sys/class/wakeup/*; do
  [ -d "$w" ] || continue
  printf '%s %s %s\n' "$(cat "$w/active_count" 2>/dev/null)" \
    "$(cat "$w/event_count" 2>/dev/null)" "$(cat "$w/name" 2>/dev/null)"
done | sort -rn | head -20

# driver-name:bus pairs that must be bound after resume.
section "resume-critical drivers"
MISSING=0
for pair in brcmfmac:pci apple-hidspi-ts:spi apple-dsi-bl:platform \
            macsmc:platform macsmc-input:platform macsmc-power:platform nvme-apple:platform; do
  drv=${pair%%:*} bus=${pair#*:}
  dir=/sys/bus/$bus/drivers/$drv
  bound=$(ls "$dir" 2>/dev/null | grep -cE '^[0-9a-f]+[.:]|^spi[0-9]' || true)
  if [ "${bound:-0}" -gt 0 ]; then
    printf 'ok      %-16s (%s devices)\n' "$drv" "$bound"
  else
    printf 'MISSING %-16s (%s)\n' "$drv" "$dir"; MISSING=1
  fi
done

section "recent PM messages"
dmesg 2>/dev/null | grep -iE 'PM: |suspend|resume|s2idle|freez' | tail -15

if [ "$SUSPEND" -eq 1 ]; then
  grep -qw freeze /sys/power/state || { echo "freeze not offered by /sys/power/state" >&2; exit 1; }
  section "suspending (s2idle); press the side button to wake"
  before=$(cat /sys/power/suspend_stats/success 2>/dev/null || echo 0)
  start=$(date +%s)
  echo freeze >/sys/power/state || { echo "write to /sys/power/state failed" >&2; exit 1; }
  after=$(cat /sys/power/suspend_stats/success 2>/dev/null || echo 0)
  printf 'woke after %ss wall time; suspend_stats success %s -> %s\n' \
    "$(( $(date +%s) - start ))" "$before" "$after"
  echo "run $0 again (without --suspend) to confirm drivers rebound"
fi
exit "$MISSING"
