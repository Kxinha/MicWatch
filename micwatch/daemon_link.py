"""The settings window's view of the tray daemon.

Since 2.0 the tray is a small C program (src/micwatch.c) and the settings
window is a separate process that only runs while it is open. They share:

  ~/.config/micwatch/config.json   both read it; the daemon reloads it through
                                   inotify and only ever writes muted_apps,
                                   known_apps and ptt_enabled
  $XDG_RUNTIME_DIR/micwatch/status the daemon's shortcut and push to talk state
  $XDG_RUNTIME_DIR/micwatch/preview this window's pid: the daemon runs its level
                                   meter until that process is gone
  $XDG_RUNTIME_DIR/micwatch/level  the live level and state, while previewing

DaemonLink offers the attributes the settings window used to read from the
1.x Qt tray object, so the window itself barely changed.
"""

from __future__ import annotations

import json
import os
import shutil
from pathlib import Path

from PySide6.QtCore import QObject, QTimer, Signal
from PySide6.QtWidgets import QMessageBox

from . import updates
from .audio import MicMonitor, set_stream_mute
from .config import APP_NAME, CONFIG_FILE, Config

DAEMON_KEYS = ("muted_apps", "known_apps", "ptt_enabled")


def run_dir() -> Path:
    runtime = os.environ.get("XDG_RUNTIME_DIR", "")
    if runtime.startswith("/"):
        return Path(runtime) / "micwatch"
    return Path(f"/tmp/micwatch-{os.getuid()}")


def _mtime(path: Path) -> tuple[int, int]:
    try:
        st = path.stat()
    except OSError:
        return (0, 0)
    return (st.st_mtime_ns, st.st_size)


class SharedConfig(Config):
    """config.json, saved without clobbering what the daemon wrote meanwhile."""

    def __init__(self) -> None:
        self._claimed: set[str] = set()
        super().__init__()
        self.stamp = _mtime(CONFIG_FILE)

    def claim(self, key: str) -> None:
        """This window changed a daemon owned key: keep ours on the next save."""
        self._claimed.add(key)

    def _disk(self) -> dict:
        try:
            raw = json.loads(CONFIG_FILE.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            return {}
        return raw if isinstance(raw, dict) else {}

    def pull_daemon_keys(self) -> bool:
        """Take the daemon's keys from disk. True when one of them changed."""
        disk, changed = self._disk(), False
        for key in DAEMON_KEYS:
            if key in disk and key not in self._claimed and disk[key] != self._data.get(key):
                self._data[key] = disk[key]
                changed = True
        self.stamp = _mtime(CONFIG_FILE)
        return changed

    def save(self) -> None:
        self.pull_daemon_keys()
        self._claimed.clear()
        super().save()
        self.stamp = _mtime(CONFIG_FILE)


class DaemonLink(QObject):
    level_changed = Signal(float)

    def __init__(self, config: SharedConfig, parent=None) -> None:
        super().__init__(parent)
        self.config = config
        self.run = run_dir()
        self.state = "idle"
        self.status: dict = {}
        self.hotkey_status = (False, "Waiting for the MicWatch tray…")
        self.release = None
        self._settings = None
        self._preview = False
        self._status_stamp = (0, 0)

        self.monitor = MicMonitor(config, self)
        self.monitor.start()
        self.updates = updates.UpdateChecker(self)
        self.updates.checked.connect(self._on_update_checked)

        self._watch = QTimer(self)          # only runs while this window is open
        self._watch.timeout.connect(self._poll_files)
        self._watch.start(400)
        self._level = QTimer(self)
        self._level.timeout.connect(self._read_level)
        self._poll_files()

    # -- the daemon ------------------------------------------------------
    def daemon_pid(self) -> int:
        pid = int(self.status.get("pid") or 0)
        if pid <= 0:
            return 0
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return 0
        except PermissionError:
            pass
        return pid

    def daemon_exe(self) -> str:
        pid = self.daemon_pid()
        if pid:
            try:
                return os.readlink(f"/proc/{pid}/exe")
            except OSError:
                pass
        return shutil.which("micwatch") or "micwatch"

    def _poll_files(self) -> None:
        stamp = _mtime(self.run / "status")
        if stamp != self._status_stamp:
            self._status_stamp = stamp
            try:
                self.status = json.loads((self.run / "status").read_text(encoding="utf-8"))
            except (OSError, ValueError):
                self.status = {}
            if self.status:
                self.hotkey_status = (
                    bool(self.status.get("hotkeys_ok")),
                    str(self.status.get("hotkeys_message", "")),
                )
            else:
                self.hotkey_status = (False, "The MicWatch tray is not running.")
            self._tell_window()
        if _mtime(CONFIG_FILE) != self.config.stamp and self.config.pull_daemon_keys():
            self._tell_window()

    def _tell_window(self) -> None:
        window = self._settings
        if window is None:
            return
        if hasattr(window, "show_hotkey_status"):
            window.show_hotkey_status(*self.hotkey_status)
        if hasattr(window, "sync_ptt"):
            window.sync_ptt()

    def _read_level(self) -> None:
        try:
            text = (self.run / "level").read_text(encoding="ascii")
            value, state = text.split()[:2]
            level = float(value)
        except (OSError, ValueError):
            return
        self.state = state
        self.level_changed.emit(level)

    # -- what the settings window calls ----------------------------------
    def set_preview(self, enabled: bool) -> None:
        """Ask the daemon for the live meter; it stops on its own when we exit."""
        self._preview = enabled
        path = self.run / "preview"
        if enabled:
            try:
                self.run.mkdir(parents=True, exist_ok=True)
                tmp = self.run / "preview.tmp"
                tmp.write_text(f"{os.getpid()}\n", encoding="ascii")
                tmp.replace(path)
            except OSError:
                return
            self._level.start(50)
        else:
            self._level.stop()
            try:
                if path.read_text(encoding="ascii").strip() == str(os.getpid()):
                    path.unlink()
            except OSError:
                pass

    def set_app_mute(self, app: str, mute: bool) -> None:
        for stream in self.monitor.streams_of(app):
            set_stream_mute(stream.index, mute)
            stream.muted = mute
        self.config.pull_daemon_keys()
        remembered = list(self.config["muted_apps"])
        if mute and self.config["remember_mutes"]:
            if app not in remembered:
                remembered.append(app)
        elif not mute and app in remembered:
            remembered.remove(app)
        if remembered != self.config["muted_apps"]:
            self.config["muted_apps"] = remembered
            self.config.claim("muted_apps")
            self.config.save()
        QTimer.singleShot(150, self._after_mute_change)

    def _after_mute_change(self) -> None:
        self.monitor.refresh()
        if self._settings is not None:
            self._settings.refresh_streams()

    def set_ptt_enabled(self, enabled: bool) -> None:
        self.config["ptt_enabled"] = bool(enabled)
        self.config.claim("ptt_enabled")
        self.config.save()
        if self._settings is not None and hasattr(self._settings, "sync_ptt"):
            self._settings.sync_ptt()

    def ptt_talking(self) -> bool:
        return bool(self.status.get("ptt_talking"))

    def ptt_problem(self) -> str:
        if not self.daemon_pid() and self.config["ptt_enabled"] and self.config["ptt_shortcut"]:
            return "the MicWatch tray is not running."
        return str(self.status.get("ptt_problem", ""))

    # The daemon follows config.json by itself; these only exist because the
    # window calls them after it saved.
    def apply_shortcuts(self) -> None:
        pass

    def apply_ptt(self) -> None:
        pass

    def apply_config(self) -> None:
        pass

    def play_sound(self, name: str) -> bool:
        """Asks the daemon to play one of its shortcut sounds now (the Test
        button): mute, unmute, ptt-on or ptt-off. False when no daemon runs."""
        if not self.daemon_pid():
            return False
        folder = run_dir()
        try:
            folder.mkdir(mode=0o700, parents=True, exist_ok=True)
            tmp = folder / "sound.tmp"
            tmp.write_text(name + "\n", encoding="utf-8")
            tmp.replace(folder / "sound")
        except OSError:
            return False
        return True

    def release_ptt_devices(self) -> None:
        pass  # the daemon hands back a device as soon as it stops being a target

    def sync_autostart_action(self) -> None:
        pass  # the tray menu reads the autostart file each time it opens

    def known_apps(self) -> list[dict]:
        """Apps recording now first, then everything seen before."""
        recording = self.monitor.recording_apps()
        seen = {entry.get("name"): entry for entry in self.config["known_apps"]}
        rows = []
        for name in recording:
            entry = seen.pop(name, {"name": name})
            rows.append({**entry, "recording": True})
        for entry in sorted(seen.values(), key=lambda e: e.get("last_seen", 0), reverse=True):
            rows.append({**entry, "recording": False})
        return rows

    # -- updates: only when the user presses the button -----------------
    def check_updates(self, announce: bool = True) -> None:
        self.updates.check()

    def _on_update_checked(self, release, newer: bool) -> None:
        self.release = release if newer else None
        if self._settings is not None:
            self._settings.show_update_result(release, newer)

    def run_update(self) -> None:
        if updates.launch_update(self.release):
            return
        QMessageBox.information(
            None,
            f"{APP_NAME} update",
            "No terminal emulator was found. Run this in a shell:<br><br>"
            f"<code>{updates.INSTALL_COMMAND}</code>",
        )

    # -- the window ------------------------------------------------------
    def open_settings(self) -> None:
        from .settings import SettingsWindow

        if self._settings is None:
            self._settings = SettingsWindow(self.config, self)
        self._settings.show()
        self._settings.raise_()
        self._settings.activateWindow()

    def about(self) -> None:
        QMessageBox.information(
            None,
            f"About {APP_NAME}",
            f"<b>{APP_NAME} {updates.current_version()}</b><br>"
            "A microphone in use tray indicator for PipeWire.<br><br>"
            "It lights up when an application is capturing from a real input device "
            "and the signal is above your threshold, and it can mute one application "
            "without touching the others.<br><br>"
            f'<a href="{updates.RELEASES_URL}">{updates.REPO}</a>',
        )

    def shutdown(self) -> None:
        self.set_preview(False)
        self.monitor.stop()
