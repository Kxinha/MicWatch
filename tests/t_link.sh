#!/usr/bin/env bash
# Daemon + settings window in a private PipeWire and D-Bus (tests/audio-sandbox.sh).
#   tests/t_link.sh [DAEMON]     DAEMON defaults to build/micwatch
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DAEMON="$(realpath "${1:-$HERE/../build/micwatch}")"
eval "$("$HERE/audio-sandbox.sh" start)"
trap '"$HERE/audio-sandbox.sh" stop "$MW_RT"' EXIT
export DBUS_SESSION_BUS_ADDRESS="unix:path=$MW_RT/bus" XDG_RUNTIME_DIR="$MW_RT" \
       XDG_CONFIG_HOME="$MW_RT/cfg" TMPDIR="$MW_RT" QT_QPA_PLATFORM=offscreen
unset WAYLAND_DISPLAY DISPLAY
mkdir -p "$XDG_CONFIG_HOME"
python3 -I "$HERE/fakehost.py" "$MW_RT/host.txt" & HOST=$!
sleep 0.5
"$DAEMON" > "$MW_RT/daemon.log" 2>&1 & D=$!
python3 -I "$HERE/t_link.py"; rc=$?

# micwatch-settings itself: a second start hands over and exits at once
S=(python3 -I -c "import sys; sys.path.insert(0, '$HERE/..'); from micwatch.settings_main import main; sys.exit(main())")
"${S[@]}" > "$MW_RT/s1.log" 2>&1 & S1=$!
sleep 2
t0=$(date +%s%N); "${S[@]}"; r2=$?; t1=$(date +%s%N)
if kill -0 $S1 2>/dev/null && [ $r2 = 0 ] && [ $(( (t1 - t0) / 1000000 )) -lt 3000 ]; then
    echo "ok   second micwatch-settings handed over in $(( (t1 - t0) / 1000000 )) ms"
else echo "FAIL second micwatch-settings (rc $r2)"; rc=1; fi
kill $S1; wait $S1 2>/dev/null
if [ -e "$MW_RT/micwatch/preview" ]; then echo "FAIL preview file left behind"; rc=1; else echo "ok   no preview file left"; fi
kill $D $HOST; wait $D 2>/dev/null
exit $rc
