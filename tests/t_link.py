#!/usr/bin/python3 -I
"""The settings window against a running daemon, inside tests/audio-sandbox.sh.

Run by tests/t_link.sh, which starts the sandbox and the daemon. Checks the
files the two processes share: status, preview, level and config.json.
"""
import json
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")

from PySide6.QtWidgets import QApplication  # noqa: E402

from micwatch.config import CONFIG_FILE  # noqa: E402
from micwatch.daemon_link import DaemonLink, SharedConfig, run_dir  # noqa: E402

app = QApplication(sys.argv[:1])
fails = 0
checks = 0


def ok(cond, what):
    global fails, checks
    checks += 1
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        fails += 1


def spin(seconds, until=lambda: False):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        app.processEvents()
        if until():
            return True
        time.sleep(0.02)
    return until()


def disk():
    try:
        return json.loads(CONFIG_FILE.read_text())
    except (OSError, ValueError):
        return {}


run = run_dir()
link = DaemonLink(SharedConfig())
link.open_settings()
win = link._settings
ok(spin(3, lambda: link.daemon_pid() > 0), "status file names a live daemon")
ok(link.hotkey_status[1] != "", "shortcut status read from the daemon: " + link.hotkey_status[1])

levels = []
link.level_changed.connect(levels.append)
link.set_preview(True)
ok(spin(3, lambda: (run / "level").exists()), "preview makes the daemon open the level file")

rec = subprocess.Popen(
    ["pw-cat", "--record", "--raw", "--format", "s16", "--rate", "48000", "--channels", "1",
     "--target", "test-mic", "-P", '{ application.name = "LinkRec" node.name = "LinkRec" }', "-"],
    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
subprocess.run([os.path.join(HERE, "audio-sandbox.sh"), "tone", os.environ["MW_RT"], "8000"], check=True)
ok(spin(6, lambda: bool(levels) and levels[-1] > 0.05),
   "live level arrives while a tone plays (%.3f)" % (levels[-1] if levels else -1))
ok(spin(3, lambda: link.state == "active"), "state from the level file is active")
ok(spin(5, lambda: any(a.get("name") == "LinkRec" for a in disk().get("known_apps", []))),
   "daemon wrote LinkRec into known_apps")

# a stale window must not erase what the daemon wrote meanwhile
link.config["known_apps"] = []
link.config["animation"] = "pulse"
link.config.save()
d = disk()
ok(any(a.get("name") == "LinkRec" for a in d.get("known_apps", [])), "settings save keeps the daemon's known_apps")
ok(d.get("animation") == "pulse", "settings save writes its own keys")

ok(spin(5, lambda: bool(link.monitor.streams_of("LinkRec"))), "monitor sees the LinkRec stream")
link.set_app_mute("LinkRec", True)
ok(spin(5, lambda: link.state == "muted"), "muting the app from settings shows muted in the daemon")
ok("LinkRec" in disk().get("muted_apps", []), "muted_apps remembered")
link.set_app_mute("LinkRec", False)
ok(spin(5, lambda: link.state in ("active", "standby")), "unmute goes back to " + link.state)
ok("LinkRec" not in disk().get("muted_apps", []), "muted_apps forgotten")

link.set_ptt_enabled(True)
ok(disk().get("ptt_enabled") is True, "ptt_enabled saved")
link.set_ptt_enabled(False)

# the Test button: the window drops a sound name, the daemon plays it and removes the file
ok(link.play_sound("unmute"), "Test button handed the sound to the daemon")
ok(spin(3, lambda: not (run / "sound").exists()), "daemon took the sound file")
samples = subprocess.run(["pactl", "list", "short", "samples"], capture_output=True, text=True).stdout
ok("micwatch-unmute" in samples, "the unmute tone went into the sample cache")
win.sound_volume.setValue(35)
ok(spin(2, lambda: disk().get("sound_volume") == 35), "volume slider saved 35")
win.sound.setChecked(False)
ok(spin(2, lambda: disk().get("shortcut_sound") is False), "sound checkbox saved")
win.ptt_sound.setChecked(False)
ok(spin(2, lambda: disk().get("ptt_sound") is False), "push to talk sound checkbox saved")

win.close()
link.shutdown()
ok(spin(3, lambda: not (run / "level").exists()), "closing the window stops the daemon's level file")

subprocess.run([os.path.join(HERE, "audio-sandbox.sh"), "tone", os.environ["MW_RT"], "0"])
rec.terminate()
print(f"{checks - fails}/{checks} passed")
sys.exit(1 if fails else 0)
