#!/usr/bin/env bash
# Shortcut sounds, inside a private PipeWire (tests/audio-sandbox.sh): fake key
# presses go in through a FIFO (MICWATCH_TEST_KEYS), a null sink records what
# the daemon plays, tests/t_sound.py checks the tones.
#   tests/t_sound.sh [DAEMON]     DAEMON defaults to build/micwatch
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DAEMON="$(realpath "${1:-$HERE/../build/micwatch}")"
eval "$("$HERE/audio-sandbox.sh" start)"
trap '"$HERE/audio-sandbox.sh" stop "$MW_RT"' EXIT
export DBUS_SESSION_BUS_ADDRESS="unix:path=$MW_RT/bus" XDG_RUNTIME_DIR="$MW_RT" \
       XDG_CONFIG_HOME="$MW_RT/cfg" TMPDIR="$MW_RT" MICWATCH_TEST_KEYS="$MW_RT/keys"
unset WAYLAND_DISPLAY DISPLAY
rc=0
ok() { if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; rc=1; fi; }

pactl load-module module-null-sink sink_name=test-out sink_properties=device.description=TestOut >/dev/null
pactl set-default-sink test-out
mkdir -p "$XDG_CONFIG_HOME/micwatch"
cfg() { printf '%s\n' "$1" > "$XDG_CONFIG_HOME/micwatch/config.json.tmp" \
        && mv "$XDG_CONFIG_HOME/micwatch/config.json.tmp" "$XDG_CONFIG_HOME/micwatch/config.json"; sleep 0.4; }
cfg '{"shortcut_mute_device": "F9"}'
mkfifo "$MW_RT/keys"
exec 7<>"$MW_RT/keys"
# key CODE VALUE: one input_event plus a SYN_REPORT
key() { python3 -I -c '
import struct, sys, time
t = time.time()
ev = lambda ty, c, v: struct.pack("<qqHHi", int(t), int(t % 1 * 1e6), ty, c, v)
sys.stdout.buffer.write(ev(1, int(sys.argv[1]), int(sys.argv[2])) + ev(0, 0, 0))' "$1" "$2" >&7; }
tap() { key "$1" 1; sleep 0.05; key "$1" 0; }

python3 -I "$HERE/fakehost.py" "$MW_RT/host.txt" & HOST=$!
sleep 0.5
"$DAEMON" > "$MW_RT/daemon.log" 2>&1 & D=$!
sleep 1.2
parecord --raw --format=s16le --rate=24000 --channels=1 -d test-out.monitor > "$MW_RT/rec.raw" & REC=$!
sleep 0.8
mark() { python3 -I -c 'import time; print(time.monotonic())' >> "$MW_RT/marks"; }
python3 -I -c 'import time; print(time.monotonic())' > "$MW_RT/start"

mark; tap 67; sleep 0.7                      # F9: mic muted   -> notes going down
muted1=$(pactl get-source-mute test-mic)
mark; tap 67; sleep 0.7                      # F9: mic open    -> notes going up
muted2=$(pactl get-source-mute test-mic)
mark; echo unmute > "$MW_RT/micwatch/sound.tmp" && mv "$MW_RT/micwatch/sound.tmp" "$MW_RT/micwatch/sound"; sleep 0.7
cfg '{"shortcut_mute_device": "F9", "shortcut_sound": false}'
mark; tap 67; sleep 0.7                      # sound off: silence
tap 67; sleep 0.3
cfg '{"shortcut_mute_device": "F9", "sound_volume": 25}'
mark; tap 67; sleep 0.7                      # quiet
tap 67; sleep 0.3
cfg '{"ptt_enabled": true, "ptt_shortcut": "F10", "ptt_release_ms": 0}'
mark; key 68 1; sleep 0.5; mark; key 68 0; sleep 0.7   # push to talk: blip up, blip down
cfg '{"ptt_enabled": true, "ptt_shortcut": "F10", "ptt_release_ms": 0, "ptt_sound": false}'
mark; key 68 1; sleep 0.5; key 68 0; sleep 0.7          # silence
kill $REC; wait $REC 2>/dev/null

ok "first F9 muted the mic ($muted1)" '[ "$muted1" = "Mute: yes" ]'
ok "second F9 opened it ($muted2)" '[ "$muted2" = "Mute: no" ]'
ok "the four tones sit in the server's sample cache" \
   '[ "$(pactl list short samples | grep -c micwatch-)" = 4 ]'
python3 -I "$HERE/t_sound.py" "$MW_RT/rec.raw" "$MW_RT/start" "$MW_RT/marks" || rc=1
ok "daemon still running" 'kill -0 $D 2>/dev/null'
kill $D $HOST; wait $D 2>/dev/null
exit $rc
