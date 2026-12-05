#!/usr/bin/env bash
# CPU and memory of a MicWatch tray in tests/audio-sandbox.sh, with
# tests/fakehost.py standing in for the Plasma panel.
#   tests/bench.sh [COMMAND...]        default: build/micwatch
#   SECONDS_PER_STATE=60 BENCH_CONFIG=path/config.json tests/bench.sh /usr/bin/micwatch
# Four states, each measured for SECONDS_PER_STATE: nothing records, an app
# records silence, an app records a 440 Hz tone (icon animates), idle again.
# CPU counts the whole process tree, children reaped meanwhile included.
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SEC=${SECONDS_PER_STATE:-60}
[ $# -gt 0 ] || set -- "$HERE/../build/micwatch"
eval "$("$HERE/audio-sandbox.sh" start)"
trap '"$HERE/audio-sandbox.sh" stop "$MW_RT"' EXIT
export DBUS_SESSION_BUS_ADDRESS="unix:path=$MW_RT/bus"
mkdir -p "$MW_RT/cfg/micwatch" "$MW_RT/tmp"
[ -n "${BENCH_CONFIG:-}" ] && cp "$BENCH_CONFIG" "$MW_RT/cfg/micwatch/config.json"
python3 -I "$HERE/fakehost.py" "$MW_RT/host.txt" & HOST=$!
sleep 1
# a Qt tray (1.x) needs a display: hand it the desktop's Wayland socket by path
wl=""; [ -n "${WAYLAND_DISPLAY:-}" ] && wl="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/${WAYLAND_DISPLAY##*/}"
env XDG_RUNTIME_DIR="$MW_RT" XDG_CONFIG_HOME="$MW_RT/cfg" TMPDIR="$MW_RT/tmp" \
    PULSE_SERVER="$PULSE_SERVER" PIPEWIRE_RUNTIME_DIR="$MW_RT" WAYLAND_DISPLAY="$wl" \
    "$@" > "$MW_RT/mw.log" 2>&1 & MW=$!

calc() { awk "BEGIN{printf \"%.3f\", $1}"; }
tree() { echo "$1"; for c in $(cat /proc/"$1"/task/*/children 2>/dev/null); do tree "$c"; done; }
ticks() { awk '{print $14+$15}' /proc/"$1"/stat 2>/dev/null || echo 0; }
reaped() { awk '{print $16+$17}' /proc/"$1"/stat; }
hz=$(getconf CLK_TCK)
mem() {
    local pss=0 rss=0 names=""
    for p in $(tree "$MW"); do
        pss=$((pss + $(awk '/^Pss:/{print $2}' /proc/$p/smaps_rollup)))
        rss=$((rss + $(awk '/^VmRSS/{print $2}' /proc/$p/status)))
        names+="$(cat /proc/$p/comm) "
    done
    echo "pss_kb=$pss rss_kb=$rss procs=[${names% }]"
}
measure() {
    declare -A t0
    for p in $(tree "$MW"); do t0[$p]=$(ticks "$p"); done
    local c0 h0 w0 start dt sum=0
    c0=$(reaped "$MW"); h0=$(cut -d' ' -f1 "$MW_RT/host.txt")
    w0=$(awk '/^voluntary/{print $2}' /proc/$MW/status); start=$(date +%s.%N)
    sleep "$SEC"
    dt=$(calc "$(date +%s.%N) - $start")
    for p in $(tree "$MW"); do [ -n "${t0[$p]:-}" ] && sum=$((sum + $(ticks "$p") - ${t0[$p]})); done
    sum=$((sum + $(reaped "$MW") - c0))
    printf '%-11s cpu=%s%% wakeups/s=%s panel_refresh/s=%s %s\n' "$1" \
        "$(calc "$sum * 100 / $hz / $dt")" \
        "$(calc "($(awk '/^voluntary/{print $2}' /proc/$MW/status) - $w0) / $dt")" \
        "$(calc "($(cut -d' ' -f1 "$MW_RT/host.txt") - $h0) / $dt")" "$(mem)"
}
sleep 12
grep -q StatusNotifierItem "$MW_RT/host.txt" || echo "warning: the tray did not register with the fake panel" >&2
measure idle
setsid pw-cat --record --raw --format s16 --rate 48000 --channels 1 --target test-mic \
    -P '{ application.name = "BenchRec" node.name = "BenchRec" }' - > /dev/null 2>&1 < /dev/null & REC=$!
sleep 6
measure rec_silent
"$HERE/audio-sandbox.sh" tone "$MW_RT" 8000
sleep 6
measure rec_loud
"$HERE/audio-sandbox.sh" tone "$MW_RT" 0
kill $REC; sleep 4
measure idle_again
kill "$MW" "$HOST" 2>/dev/null; wait "$MW" 2>/dev/null
