# MicWatch

A microphone in-use tray indicator for PipeWire, built for KDE Plasma.

It lights up when the microphone is **actually being used** — you decide what that means,
with a threshold in dBFS you set yourself — it lets you **mute one application's microphone
without touching the others**, it gives you a **push-to-talk key** that keeps the mic shut
until you hold it, and it can do all that from a **global keyboard shortcut** that works
even inside a fullscreen game.

![Icon styles and states](docs/states.png)

![Animations](docs/animations.png)

## Why not the built-in one

Plasma's microphone indicator lights up the moment any application *opens* the input
device, even when nothing is going through it. MicWatch separates the two:

| State | Meaning | Default colour |
|-------|---------|----------------|
| Idle | nothing is recording | grey `#6e7681` |
| Open, quiet | an app holds the mic, but the signal is below your threshold | amber `#e3b341` |
| In use | the signal is above your threshold | green `#3fb950` |
| Muted | you muted the app (or the device); the icon gets a slash | red `#e5534b` |

## Install

| You want | Command |
|----------|---------|
| The native package for your distro (Fedora, Debian/Ubuntu, Arch), or the self-contained build where PySide6 is not packaged | `curl -fsSL https://raw.githubusercontent.com/Kxinha/MicWatch-KDE/main/install-online.sh \| sh` |
| Fedora package by hand | `sudo dnf install ./micwatch-kde-2.0.0-1.x86_64.rpm` |
| Debian / Ubuntu package by hand | `sudo apt install ./micwatch-kde_2.0.0-1_amd64.deb` |
| Arch package by hand | `sudo pacman -U ./micwatch-kde-2.0.0-1-x86_64.pkg.tar.zst` |
| No install at all | `chmod +x MicWatch-KDE-x86_64.AppImage && ./MicWatch-KDE-x86_64.AppImage` |
| From a clone, into `~/.local` | `git clone https://github.com/Kxinha/MicWatch-KDE.git && cd MicWatch-KDE && ./install.sh && micwatch` |

Packages are on the [GitHub releases](https://github.com/Kxinha/MicWatch-KDE/releases/latest)
and the [GitLab releases](https://gitlab.com/kxinha/MicWatch-KDE/-/releases).

The AppImage is **self-contained** (Python and Qt/PySide6 for the settings window travel
inside it), so it runs on any distro, including the ones that do not package PySide6 at
all (Ubuntu 24.04). Double-clicking it needs `libfuse2`; without it, run
`./MicWatch-KDE-x86_64.AppImage --appimage-extract-and-run`, or use the installer above,
which unpacks it into `~/.local` and needs no FUSE.

### Requirements

- a PulseAudio compatible sound server: PipeWire with `pipewire-pulse` (every KDE distro
  ships it), or PulseAudio itself
- `pactl` (`pulseaudio-utils` / `libpulse`) and Python 3.11+ with PySide6, both only for
  the settings window
- only for the global shortcuts and push to talk: your user in the `input` group

The packages are x86_64. On another architecture, `./install.sh` from a clone builds the
tray against the system C library (`make LIBC=1`).

## Performance

Since 2.0 the tray is a small C program (`src/`, about 100 KB, no libc, no Qt, no Python).
It sleeps until the sound server, the panel, the keyboard or the config file has something
to say, so it uses **no CPU at all while nothing records**. The settings window is a
separate Python/Qt program that only runs while it is open.

Measured on Arch Linux (kernel 7.3, PipeWire 1.6.12) with the default settings, 60 s per state,
CPU over the whole process tree (1.x spawns `pactl` and `pw-cat`):

| State | 2.0.0 (C) CPU | 1.4.1 (Python) CPU | 2.0.0 RAM (PSS) | 1.4.1 RAM (PSS) |
|-------|---------------|--------------------|-----------------|-----------------|
| Nothing records | **0.000 %**, 0 wakeups/s | 0.217 %, 6 wakeups/s | **240 KB** | 44.5 MB |
| An app records silence | **0.000 %**, 16.7 wakeups/s | 1.150 %, 43 wakeups/s | **248 KB** | 59.7 MB |
| An app records sound, icon animating | **0.267 %**, 54 wakeups/s | 1.283 %, 83 wakeups/s | **248 KB** | 59.6 MB |
| Idle again | **0.000 %** | 0.200 % | **248 KB** | 57.5 MB |

| Panel updates per second | 2.0.0 | 1.4.1 |
|--------------------------|-------|-------|
| App records silence | **0** | 66.7 |
| Icon animating at 20 fps | **20** (one per frame) | 40 |

RSS of 2.0.0 is the same as its PSS (248 KB, nothing shared); 1.4.1 was 111 to 135 MB RSS.

Reproduce it with `tests/bench.sh` (any tray command, 1.x included): it runs the tray in
a private PipeWire and D-Bus with a fake panel that re-reads the icon on every change,
like Plasma, and measures four states for 60 s each.

## Screenshots

Pick an icon, an animation and a colour per state. The three icons at the top are a live
preview — the "In use" one plays the animation you selected:

![Appearance tab](docs/settings-appearance.png)

Set the threshold against a live dB meter. The amber line is the threshold, the white line
is the peak; *Set just above noise* listens for 3 seconds and parks the threshold 7 dB
above your room noise:

![Detection tab](docs/settings-detection.png)

Start with the session, hide the icon while idle, or drop the separate "quiet" colour:

![Behaviour tab](docs/settings-behaviour.png)

## Per-application mute

Right-click the tray icon and you get one entry per program currently recording:

```
Microphone in use — vesktop  ·  Level: -31 dB
────────────────────────────────────────────
[x] Mute vesktop
[ ] Mute Firefox
    Unmute obs (remembered)
────────────────────────────────────────────
[ ] Mute the microphone device
```

Muting an app mutes **only that application's capture stream** (`source-output`), so a
call keeps working while a game, a browser tab or a recorder hears silence.

![Tray menu](docs/tray-menu.png)

Right at the top of the menu sits **Mute Mic** — the panic button. It mutes every input
device at once, the way a hardware switch would: no application hears anything, whichever
microphone it opened. The tray icon turns red with a slash even when nothing is recording,
so you can see the mic is off at a glance. Bind it to a shortcut in
**Apps & shortcuts → Mute / unmute the microphone itself**.

Muted apps are remembered by name: when the program opens the microphone again — after a
restart, or in a new call — MicWatch re-mutes it automatically. Turn that off in
**Behaviour → Remember muted apps**.

The Detection tab lists the same applications with a **capture volume slider** (0–150%)
next to each mute box, so you can ride one program's mic gain without touching the device.

While everything recording is muted, the tray icon turns red with a slash and MicWatch
stops metering — it will not open the microphone to measure something that is silent.

## Push to talk

The microphone stays muted for every application until you hold a key, and closes again
when you let go:

![Push to talk](docs/settings-ptt.png)

- **Talk key** — a plain key like `V` is the usual choice, but any combination KDE would
  accept works too (`Ctrl+Space`, `Meta+F9`), recorded the same way as every other
  shortcut here.
- **Microphone** — hold one microphone shut and leave the others alone, or pick
  *Every microphone*.
- **Mode** — *push to talk*, or *push to mute* for the same thing inverted: open until
  you hold the key.
- **Stay open after release** — keeps the mic open for a moment after you let go, so the
  end of a word is not clipped. 250 ms by default; set it to 0 to cut instantly.
- **Play a sound** — a soft blip when the mic opens (higher) and when it closes (lower).
  On by default; the volume is the one under *Apps & shortcuts*.

The key is read straight from `/dev/input`, so it fires in a fullscreen game, over a
video, on Wayland and on X11 — whatever has focus, and whichever keyboard you press it
on, including the second device a gaming keyboard exposes its extra keys through. The
modifiers only have to be held, not held *alone*: `V` still talks while you are holding
Shift to run.

**It never leaves you muted by accident.** Switching it off, picking another microphone,
losing the keyboard, quitting MicWatch and logging out of the session all hand the
microphone back open. The one case it cannot cover is MicWatch being killed outright
(`SIGKILL`), which no process can react to.

While push to talk is on it owns the microphone device, so the tray's **Mute Mic** entry
and the device shortcut are overridden on the next key press. The tray icon shows the
state: red with a slash while the mic is shut, and it lights up the moment you press.

## Applications and shortcuts

MicWatch keeps a list of everything that has used your microphone — browsers included —
so you can act on an application even while it is idle:

![Apps and shortcuts](docs/settings-apps.png)

Each row gives you a **mute** box, the **capture volume** while it is recording, and a
**global shortcut**. Pressing that combination toggles the mute for that one application:
your call keeps working while a game, a recorder or a browser tab hears silence. Muting an
idle app is remembered, so it applies the moment that app opens the microphone again.

Two more shortcuts cover everything at once: *mute every recording app* and *mute the
input device*.

Every shortcut plays a short sound, so you know what happened without looking: two notes
going **down** when it mutes, going **up** when the mic opens again. Turn it off or set
its volume under the shortcuts, and press **Test** to hear it. The sounds are kept in the
sound server's sample cache, so playing one costs a single message and no extra process,
and they still play when KDE's notification sounds are muted.

### How the shortcuts work

A Qt shortcut only fires while the window has focus, which is useless mid-call, so
MicWatch reads the keyboards directly from `/dev/input`. The combination then works on
Wayland and X11, in a fullscreen game, whatever has focus. Any combination KDE would
accept works — `Shift+B`, `Ctrl+Alt+M`, `Meta+F9`, `Ctrl+Shift+PgDown` — recorded the same
way KDE records them: click the button and press the keys.

Nothing is grabbed and nothing is logged: the listener only compares each key press
against the combinations you configured, and it does not even start until you set one.

One requirement, checked in the UI, which tells you exactly what to do if either is
missing:

- your user in the `input` group — `sudo usermod -aG input $USER`, then log back in
  (a reboot is surest: groups are fixed at login, and the systemd user manager that
  starts MicWatch can outlive a plain logout). MicWatch tells you which of the two is
  missing, and says so when you are already in the group and only need to log back in.

## Features

- **Push to talk** — hold a key to open the mic, on the microphone of your choice, with a
  push-to-mute mode and an adjustable release delay.
- **Per-application mute** from the tray menu, remembered across restarts of the app.
- **Global shortcut per application** (`Shift+B`, `Ctrl+Alt+M`, …) that works in fullscreen.
- **Shortcut sounds** — notes going down on mute, up on unmute, a blip for push to talk,
  with their own volume and a Test button.
- **List of every app that has used the mic**, browsers included, with mute and shortcut
  for each — even while they are idle.
- **Per-application capture volume** (0–150%) from the Detection tab.
- **Device mute** for every application at once.
- **Icon size slider** — every style fills the tray slot at 100%, dial it down to taste.
- **26 icon styles** — microphone (outline/solid/circle/badge/hexagon), headset mic,
  studio mic, dot, dot with ring, LED tile, diamond, record, ring meter, double ring,
  gauge, pie, pill meter, level bars, wide bars, radial bars, waveform, signal waves,
  heartbeat line, radio tower, speech bubble and a watching eye. Picked from a visual grid.
- **25 animations** — pulse, breathe, blink, fast strobe, glow halo, ripple rings, bounce,
  wobble, spin, heartbeat, follow-the-level, glow-with-the-level, rainbow, siren,
  **crazy rainbow**, **glitch**, **hard glitch**, **neon flicker**, **jelly**, **shake**,
  **swing**, **zoom**, **orbit** and **VHS tracking** — or none at all.
- **Full colour control** — one colour per state (idle, quiet, in use, muted), hex field,
  colour picker and 24 presets.
- **Update check on demand** — one button, one click to upgrade, and nothing runs in the
  background unless you ask.
- **User-defined threshold in dBFS** — live meter on a dB scale (−60 … 0 dB), a numeric
  readout, and a *Set just above noise* button.
- **Pick which input to measure** — follow the recording app, or pin one device.
- Fast attack / adjustable release, so the icon reacts on the first syllable and does not
  strobe between words; plus a hold time after speech stops.
- Ignores monitor-of-sink streams; virtual sources (screen share, loopback) are opt-in.
- Ignore list for apps you do not care about (`easyeffects`, `obs`, …).
- Optional: hide the icon completely while nothing is recording.
- Tooltip and menu show **which** applications are recording and from which device.
- **Start on login** from the tray menu or the Behaviour tab.

## Staying up to date

MicWatch **never phones home on its own** — there is no background check, no timer and no
telemetry. It looks for a new release only when you press the button:

- **Settings → Behaviour → Updates → Check for updates**, or **Check for updates…** in the
  tray menu.
- If something newer exists, the settings window says which version and offers
  **Update now** and the release page.
- **Update now** opens a terminal running the installer for your distro, so you can type
  your password and watch it happen. Running from the AppImage, it downloads the new
  AppImage and replaces the one you are running instead.

## Privacy

MicWatch never opens the microphone on its own. The level meter only runs while some other
application is already recording (or while you tick *Live meter* in the settings window to
calibrate). With the threshold turned off it never touches the microphone at all — it just
reads the list of recording streams.

## How it works

- The tray daemon talks the PulseAudio native protocol to `pipewire-pulse` directly: the
  server tells it *who* is recording and from which source, as it happens, with no
  polling. Streams reading a sink monitor are loopback, not microphone use.
- While an app records, the daemon opens its own 16 kHz mono capture (it shows up as
  `MicWatch Meter`) and measures RMS per 30 ms block, converted to dBFS.
- Muting sets the mute flag of that application's stream, or of the device, through the
  same connection.
- The icon is drawn by the daemon itself and sent to the panel over D-Bus
  (StatusNotifierItem) only when its pixels change; the tooltip at most once a second.
- Global shortcuts and push to talk read `/dev/input/event*` with nothing grabbed.

A quiet room measures around −50 dB and speech lands between −35 and −20 dB, which is why
the default threshold is −42 dB.

Config lives in `~/.config/micwatch/config.json`; every change in the settings window is
applied and saved immediately.

## Start with the session

Two equivalent switches, both writing `~/.config/autostart/micwatch.desktop`:

- right-click the tray icon → **Start on login**
- **Settings → Behaviour → Startup → Start MicWatch automatically on login**

It also shows up in **System Settings → Autostart**, and a single-instance lock keeps a
second copy from starting if one is already running.

To avoid two microphone icons, disable Plasma's own:
**System Settings → Quick Settings → System Tray → Entries → Microphone → Disabled**.

## Layout

```
src/micwatch.c          the tray daemon: state, menu, mutes, push to talk, main loop
src/pulse.h             PulseAudio native protocol client (streams, mutes, the meter)
src/dbus.h              D-Bus client (StatusNotifierItem and the dbusmenu)
src/draw.h              every icon style and animation, painted in software
src/keys.h              global shortcuts from /dev/input
src/json.h rt.h         config.json, and the syscalls the daemon uses (no libc)
micwatch/settings.py    settings window with the live dB meter (micwatch-settings)
micwatch/daemon_link.py what the window shares with the daemon (config, status, meter)
micwatch/icons.py       the same icons in QPainter, for the window's previews
micwatch/audio.py       app list and per-app volume for the window (pactl)
packaging/              rpm spec, deb/arch/AppImage build script
tests/                  sandboxed tests and the benchmark
assets/gen_icons.py     regenerates the application icons
```

`make` builds the daemon into `build/micwatch`; `packaging/build-packages.sh` builds every
package into `dist/`. Tests: `tests/t_link.sh` (daemon and settings window together, in a
private PipeWire) and `tests/t_render.py` (C icons against the QPainter ones).

## License

MIT — see [LICENSE](LICENSE).
