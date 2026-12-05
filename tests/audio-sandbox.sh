#!/usr/bin/env bash
# A private PipeWire + pipewire-pulse + WirePlumber with every hardware monitor
# turned off, so tests never see or touch a real sound card.
#   eval "$(tests/audio-sandbox.sh start)"   exports MW_RT, PULSE_SERVER, PIPEWIRE_RUNTIME_DIR
#   tests/audio-sandbox.sh tone "$MW_RT" 8000   feeds a sine into test-mic
#   tests/audio-sandbox.sh stop "$MW_RT"
# It runs on its own private D-Bus too (dbus-daemon --session), so WirePlumber
# never talks to the desktop session.
set -euo pipefail

start() {
    local rt
    rt="$(mktemp -d /tmp/mw-rt.XXXXXX)"
    chmod 700 "$rt"
    mkdir -p "$rt/config/wireplumber/wireplumber.conf.d" "$rt/state" "$rt/cache"
    mkdir -p "$rt/config/pipewire/pipewire.conf.d"
    # Profile "mwtest" = WirePlumber's own "policy" profile (linking, defaults)
    # without hardware.audio / bluetooth / video, plus its systemwide and
    # stateless mixins so nothing talks to logind, portals or saved state.
    cat > "$rt/config/wireplumber/wireplumber.conf.d/99-mwtest.conf" <<'CONF'
wireplumber.profiles = {
  mwtest = {
    inherits = [ policy, mixin.systemwide-session, mixin.stateless ]
  }
}
CONF
    (
        export XDG_RUNTIME_DIR="$rt" PIPEWIRE_RUNTIME_DIR="$rt" XDG_CONFIG_HOME="$rt/config" \
               XDG_STATE_HOME="$rt/state" XDG_CACHE_HOME="$rt/cache" PULSE_RUNTIME_PATH="$rt/pulse"
        unset PIPEWIRE_REMOTE PULSE_SERVER DISPLAY WAYLAND_DISPLAY
        export GIO_USE_VFS=local
        dbus-daemon --session --fork --address="unix:path=$rt/bus" --print-pid > "$rt/dbus.pid"
        export DBUS_SESSION_BUS_ADDRESS="unix:path=$rt/bus"
        setsid pipewire > "$rt/pipewire.log" 2>&1 < /dev/null & echo $! > "$rt/pipewire.pid"
        for _ in $(seq 50); do [ -S "$rt/pipewire-0" ] && break; sleep 0.1; done
        setsid wireplumber -p mwtest > "$rt/wireplumber.log" 2>&1 < /dev/null & echo $! > "$rt/wireplumber.pid"
        setsid pipewire-pulse > "$rt/pulse.log" 2>&1 < /dev/null & echo $! > "$rt/pulse.pid"
        for _ in $(seq 50); do [ -S "$rt/pulse/native" ] && break; sleep 0.1; done
        # The fake microphone is a loopback, like a real filter-chain mic: its
        # playback side "test-mic" is a true Audio/Source and whatever plays
        # into its capture side "tone-in" comes out of it. (A null-audio-sink
        # with media.class Audio/Source stalls WirePlumber, only the
        # Audio/Source/Virtual flavour works there.)
        setsid pw-loopback -n test-mic-loop \
            --capture-props='{ node.name = "tone-in" node.description = "Tone In" media.class = "Audio/Sink" audio.position = [ MONO ] }' \
            --playback-props='{ node.name = "test-mic" node.description = "Test Mic" media.class = "Audio/Source" audio.position = [ MONO ] }' \
            > "$rt/loopback.log" 2>&1 < /dev/null & echo $! > "$rt/loopback.pid"
        for _ in $(seq 50); do pactl list short sources 2>/dev/null | grep -q test-mic && break; sleep 0.1; done
    )
    [ -S "$rt/pulse/native" ] || { echo "sandbox did not start, logs in $rt" >&2; exit 1; }
    echo "export MW_RT='$rt' PULSE_SERVER='unix:$rt/pulse/native' PIPEWIRE_RUNTIME_DIR='$rt';"
}

stop() {
    local rt="$1"
    [ -n "$rt" ] && [ -d "$rt" ] || return 0
    [ -f "$rt/tone.pid" ] && kill -- "-$(cat "$rt/tone.pid")" 2>/dev/null || true
    for f in loopback pulse wireplumber pipewire; do
        [ -f "$rt/$f.pid" ] && kill "$(cat "$rt/$f.pid")" 2>/dev/null || true
    done
    sleep 0.3
    [ -f "$rt/dbus.pid" ] && kill "$(head -1 "$rt/dbus.pid")" 2>/dev/null || true
    # a gvfs mount can appear inside the runtime dir if anything woke gvfsd
    if mountpoint -q "$rt/gvfs" 2>/dev/null; then fusermount3 -u "$rt/gvfs" 2>/dev/null || fusermount -u "$rt/gvfs" 2>/dev/null || true; fi
    rm -rf "$rt"
}

# tone DIR AMP: plays a 440 Hz sine into test-mic until "tone DIR 0" or stop
tone() {
    local rt="$1" amp="${2:-8000}"
    export PIPEWIRE_RUNTIME_DIR="$rt"
    [ -f "$rt/tone.pid" ] && { kill -- "-$(cat "$rt/tone.pid")" 2>/dev/null || true; rm -f "$rt/tone.pid"; }
    [ "$amp" = 0 ] && return 0
    setsid sh -c 'python3 -I -c "
import math, struct, sys
amp = int(sys.argv[1])
buf = b\"\".join(struct.pack(\"<h\", int(amp * math.sin(2 * math.pi * 440 * i / 16000))) for i in range(1600))
out = sys.stdout.buffer
while True:
    out.write(buf)
" "$1" | exec pw-cat --playback --raw --format s16 --rate 16000 --channels 1 --target tone-in -P "{ node.name = test-tone }" -' sh "$amp" \
        > /dev/null 2>&1 < /dev/null & echo $! > "$rt/tone.pid"
}

case "${1:-}" in
    start) start ;;
    stop) stop "${2:-}" ;;
    tone) tone "${2:?DIR}" "${3:-8000}" ;;
    *) echo "usage: $0 start | stop DIR | tone DIR [AMP]" >&2; exit 2 ;;
esac
