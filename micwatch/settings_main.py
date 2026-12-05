"""micwatch-settings: the settings window, started by the tray daemon.

    micwatch-settings                  open the window
    micwatch-settings --check-updates  open it and ask GitHub for a new release
    micwatch-settings --about          the About box

It runs only while the window is open. A second start hands its arguments to
the window that is already open and exits.
"""

from __future__ import annotations

import fcntl
import os
import signal
import sys

from PySide6.QtCore import QTimer
from PySide6.QtWidgets import QApplication

from .config import APP_NAME
from .daemon_link import DaemonLink, SharedConfig, run_dir

USAGE = "usage: micwatch-settings [--check-updates | --about | --version]\n"


def _take_lock():
    """The open lock file when this is the only window, else None."""
    run = run_dir()
    try:
        run.mkdir(parents=True, exist_ok=True)
        fd = os.open(run / "settings.lock", os.O_RDWR | os.O_CREAT | os.O_CLOEXEC, 0o600)
    except OSError:
        return -1  # no runtime dir: just run
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        os.close(fd)
        return None
    os.ftruncate(fd, 0)
    os.write(fd, f"{os.getpid()}\n".encode())
    return fd


def _hand_over(args: list[str]) -> bool:
    """Pass the request to the window already open. True when it took it."""
    run = run_dir()
    try:
        pid = int((run / "settings.lock").read_text().strip())
        tmp = run / "settings.request.tmp"
        tmp.write_text(" ".join(args) or "open", encoding="utf-8")
        tmp.replace(run / "settings.request")
        os.kill(pid, signal.SIGUSR1)
    except (OSError, ValueError):
        return False
    return True


def main(argv: list[str] | None = None) -> int:
    argv = list(sys.argv if argv is None else argv)
    args = argv[1:]
    for a in args:
        if a == "--version":
            from . import __version__

            print(f"micwatch-settings {__version__}")
            return 0
        if a in ("-h", "--help"):
            sys.stdout.write(USAGE)
            return 0
        if a not in ("--check-updates", "--about"):
            sys.stderr.write(USAGE)
            return 2

    lock = _take_lock()
    if lock is None:
        return 0 if _hand_over(args) else 1

    app = QApplication(argv[:1])
    app.setApplicationName(APP_NAME)
    app.setDesktopFileName("micwatch")
    app.setQuitOnLastWindowClosed(False)

    link = DaemonLink(SharedConfig())

    def run(request: list[str]) -> None:
        if "--about" in request:
            link.about()
            if link._settings is None or not link._settings.isVisible():
                QTimer.singleShot(0, quit_if_idle)
            return
        link.open_settings()
        if "--check-updates" in request:
            link._settings._check_updates()

    pending = []

    def on_request() -> None:
        while pending:
            pending.pop()
            try:
                path = run_dir() / "settings.request"
                request = path.read_text(encoding="utf-8").split()
                path.unlink()
            except OSError:
                request = []
            run(request)

    def quit_if_idle() -> None:
        if not any(w.isVisible() for w in app.topLevelWidgets()):
            link.shutdown()
            app.quit()

    # after a close the window may reopen right away (Reset to defaults)
    app.lastWindowClosed.connect(lambda: QTimer.singleShot(0, quit_if_idle))

    for _sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(_sig, lambda *_: (link.shutdown(), app.quit()))
    signal.signal(signal.SIGUSR1, lambda *_: pending.append(1))
    tick = QTimer()
    tick.timeout.connect(on_request)  # also lets Python see the signals
    tick.start(200)

    run(args)
    code = app.exec()
    link.shutdown()
    return code


if __name__ == "__main__":
    sys.exit(main())
