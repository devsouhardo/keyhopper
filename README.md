<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/logo-dark.svg">
    <img src="docs/logo-light.svg" alt="keyhopper" width="305">
  </picture>
</p>

Hop your keyboard and touchpad to another machine with one hotkey. Linux, macOS and Windows.

Press **Super + Ctrl + K** on your laptop and everything you type, and every
swipe and click on the touchpad, goes to your desktop instead. Press it again
and they come back. It works on
Wayland (Hyprland, Sway, GNOME, KDE) and X11, because it works below the
compositor, at the Linux input layer. Linux, macOS and Windows machines can
control each other. See [macOS and Windows](#macos-and-windows) for setup and
differences. The rest of this page describes Linux.

```
 laptop (sender)                                     desktop (receiver)
┌──────────────────────┐   ssh (over LAN / Tailscale)   ┌──────────────────────────┐
│ keyhopper            │ ─────────────────────────────▶ │ keyhopper-recv           │
│  grabs keyboard and  │   raw evdev events,            │  virtual copies of those │
│  touchpad/mouse      │   10 bytes each                │  devices (uinput)        │
│  (evdev EVIOCGRAB)   │                                │  → compositor → app      │
└──────────────────────┘                                └──────────────────────────┘
```

- **Measured.** See [Latency](#latency) for network estimates and [Python vs Blood](docs/blood-benchmarks.md) for local results.
- **Native.** Compiled Blood executable, Linux device bindings and OpenSSH. No Python runtime, daemon or additional listening port. (A Windows receiver needs a small per-user agent.)
- **Secure.** Keys travel inside SSH; the receiver only exists while a session is connected.
- **Every key.** Super, media keys and compositor shortcuts all work. The receiver uses its own keyboard layout.
- **Real touchpad.** The receiver gets a copy of your touchpad, so tap-to-click, two-finger scroll and gestures
  work and follow the receiver's own touchpad settings. Mice work too.
- **Recovery.** The receiver releases held keys on disconnect. The sender returns control locally if no alternate route succeeds.

## Install

Build from a checkout with GNU Make, Clang, Linux userspace headers and
[Blood 0.0.26](https://github.com/anomalyco/blood/releases/tag/v0.0.26).
The Makefile looks for `blood` on PATH or in `~/.blood/toolchains/v0.0.26/`.
Pass `BLOOD=/path/to/blood` to override it. The Linux build targets 64-bit
little-endian systems and has been tested on x86-64.

On each machine, choose its role.

```sh
git clone https://github.com/devsouhardo/keyhopper
cd keyhopper
./install.sh sender     # on the machine whose keyboard you use
./install.sh receiver   # on the machine you want to type on
```

Running `./install.sh` without arguments installs both roles. To build without
installing, run `make`. The files in `build/` are two names for one executable.
Keep the names `keyhopper` and `keyhopper-recv` when copying them to machines
with compatible CPU and libc versions. Only the build machine needs Blood.

The sender must be able to `ssh RECEIVER` without a password prompt (an SSH key,
or an agent that's available to your desktop session).

Check it works and see how fast it is:

```sh
keyhopper --bench my-desktop
```

## macOS and Windows

These backends are new. Automated tests cover both on real macOS and Windows
systems, but full sessions between machines have had little use, so expect
rough edges. The latency and battery figures on this page come from Linux.

Both use the same protocol, heartbeat and idle behavior as Linux. Input is
captured only while sharing. When control is local, the event tap or hooks are
removed and keyhopper sleeps. `--keyboard-only` never installs a pointer hook.

**macOS** (needs the Xcode command line tools)

- Install with `./install.sh`, as on Linux.
- **Sender:** allow keyhopper, or the app that launches it, under System
  Settings > Privacy & Security > **Accessibility**. Rebuilding can reset this.
- **Receiver:** turn on Remote Login, then allow `sshd-keygen-wrapper` in the
  same list. macOS adds it after the first attempt.
- For a hotkey, make a Shortcuts shortcut that runs a shell script with the
  full path, `~/.local/bin/keyhopper --persistent my-desktop`. Super is Command.
- Sharing does not start while a password field has focus, because macOS hides
  those keys from every application.

**Windows** (10 version 1809 or later, with Clang and the Windows SDK to build)

- Install with `.\install.ps1`, optionally followed by `sender` or `receiver`.
- **Sender:** bind `%USERPROFILE%\.local\bin\keyhopper.exe --persistent my-desktop`
  to a shortcut, for example with PowerToys Keyboard Manager.
- **Receiver:** turn on the OpenSSH Server feature. Windows runs it outside the
  desktop session, so the installer starts `keyhopper-recv --agent` at sign-in
  to do the typing. Its local pipe accepts only your own account.
- On any sender that targets Windows, set the receiver's path:
  `export KEYHOPPER_REMOTE='.local\bin\keyhopper-recv.exe'`
- Windows does not let normal programs capture or type into administrator
  windows, UAC prompts or the sign-in screen. Win+L and Ctrl+Alt+Del stay local.

**What differs from Linux**

- Neither system lets a program create a virtual touchpad. A Linux touchpad
  controlling one of them gets movement, taps, two- and three-finger clicks
  and two-finger scrolling. Swipes and pinches are ignored.
- A Mac or Windows sender sends its touchpad as a mouse with smooth scrolling,
  so its system gestures do not reach the other machine.
- Pointer acceleration from the sender is included in the motion, and a Linux
  or Windows receiver then applies its own.

## Repeat switching

Install the new build on both machines and bind the same command to your hotkey.

```sh
keyhopper --persistent my-desktop
```

The first call starts sharing. Press **Super + Ctrl + K** to return to local
control. The sender closes its input descriptors, and the receiver releases
held keys, buttons and contacts. SSH and the virtual devices stay ready for
60 seconds. Run the same command within that window to resume. The first
process stays running, so use a second terminal when testing without a hotkey.

- Add `--keyboard-only` on every invocation to keep pointers local.
- Use `keyhopper --stop` to close an active or idle session immediately.
- The original SSH options and destination remain in effect. Stop first to
  change host, credentials, receiver command or pointer mode.
- A changed device description triggers a new connection. Without a fallback,
  a disconnected session stays local until you invoke the command again.
- Regular persistent sessions use protocol v3. One-shot sessions use v2.
  Update both endpoints before enabling automatic fallback (v4).

See the [session and transport benchmarks](docs/sessions.md) for cold starts,
repeat activations and the experimental mutual TLS comparison.

## Battery use

While sharing, the sender writes input immediately. It attaches a health
check to the next report once 500 ms have passed since the last reply. If
there is no input, it sleeps up to two seconds before probing. The overall
deadline remains 2.5 seconds from the previous reply. A quiet link thus has
about 500 ms to respond. Longer network stalls can trigger fallback or
return control locally.

When control is local, the parked sender closes the input devices and waits
for the next toggle, SSH disconnect or idle expiry. Keyhopper sends no probes
in this state. Persistent sessions respect any SSH keepalives already set
in your SSH configuration. Use `keyhopper --stop` to close the session early.

See [battery and latency measurements](docs/battery.md) for results and limits.

## Automatic LAN and Tailscale fallback

Configure two SSH aliases for **the same machine and user**. The example
uses `desktop-lan` for a local address and `desktop-tail` for the desktop's
Tailscale name. Verify both SSH host keys before use. If the LAN IP can
change, set its [HostKeyAlias](https://man.openbsd.org/ssh_config#HostKeyAlias)
to the desktop's existing verified identity. Keyhopper requires strict SSH
host key checking on both routes. You choose which aliases belong together.

```sh
keyhopper --bench desktop-lan --fallback desktop-tail
keyhopper --persistent desktop-lan --fallback desktop-tail
```

Use the second command for your usual toggle shortcut. The benchmark reports
which route answered without capturing input or creating virtual devices.

- A new session tries LAN first. A failed connection, a failed host key
  check or a silent primary triggers one attempt over Tailscale. The primary
  setup budget is 1.2 seconds. Initial fallback setup gets up to 5 seconds.
- A live session keeps the selected route, including during the 60-second
  idle window. If the parked LAN connection fails to resume, the same toggle
  tries Tailscale. To retry LAN immediately, run `keyhopper --stop` and toggle
  again. Fallback does not rewrite the LAN address or firewall.
- If LAN drops while sharing, the sender detects the failure by I/O or
  heartbeat and keeps the grab for a short handoff (up to 1.5 seconds of
  backup setup). Reports from the gap are discarded. Release held keys,
  buttons and contacts before the handoff completes. If input remains held,
  the backup fails, or you cancel, control returns locally.
- Both routes must reach the same desktop runtime directory. Routed receivers
  use a per-sender-hostname lock there. A replacement requests cleanup and
  waits for the previous receiver to release its devices. Give different
  sender machines distinct hostnames.

## Bind a hotkey

`keyhopper HOST` toggles: run it once to start, again to stop. While sharing,
the sender's keyboard is grabbed, so your compositor can't see the hotkey;
keyhopper watches for **Super + Ctrl + K** itself and returns control locally.

Use `keyhopper --keyboard-only HOST` to share just the keyboard and keep the
touchpad and mouse on the sender.

**Hyprland (Omarchy, `~/.config/hypr/bindings.lua`)**

Omarchy already binds **Super + Ctrl + K** to "Herdr keybindings", and Hyprland
runs both bindings, which opens that menu every time you switch. `o.rebind`
replaces Omarchy's binding (or pick a different key with `o.bind`):

```lua
o.rebind("SUPER + CTRL + K", "Type on my-desktop", "keyhopper my-desktop")
```

**Hyprland (`hyprland.conf`)**

```
bind = SUPER CTRL, K, exec, keyhopper my-desktop
```

Check nothing else uses the key first: `hyprctl binds | grep -B3 -A6 "key: K"`.

**Sway**

```
bindsym Mod4+Ctrl+k exec keyhopper my-desktop
```

On GNOME or KDE, add a custom shortcut that runs `keyhopper my-desktop`.

The default Blood sender and receiver use protocol v2 and work with the earlier Python
v2 peer. End any active Python session before upgrading the sender. The new
toggle uses a kernel lock in `$XDG_RUNTIME_DIR/keyhopper.lock` instead of a PID
file. An incompatible greeting aborts setup before any grabs.

## Permissions

- **Sender:** reads `/dev/input/event*`, so your user needs to be in the `input` group:
  `sudo usermod -aG input $USER`, then log out and back in.
- **Receiver:** writes `/dev/uinput`. On most systemd desktops the logged-in
  user already has access. If not:

  ```sh
  echo 'KERNEL=="uinput", GROUP="input", MODE="0660", OPTIONS+="static_node=uinput"' \
    | sudo tee /etc/udev/rules.d/60-keyhopper-uinput.rules
  sudo udevadm control --reload && sudo udevadm trigger
  sudo usermod -aG input $USER
  ```

## Configuration

| Variable | Default | Purpose |
| --- | --- | --- |
| `KEYHOPPER_HOST` | none | Receiver to use when no host is given |
| `KEYHOPPER_SSH_OPTS` | none | Extra `ssh` options, e.g. `-i ~/.ssh/keyhopper -p 2222` |
| `KEYHOPPER_REMOTE` | `~/.local/bin/keyhopper-recv` | Command to run on the receiver |
| `KEYHOPPER_IDLE_SECONDS` | `60` | Seconds to retain a parked persistent session (1–60) |

## Latency

See the [input latency report](docs/input-latency.md) for continuous typing,
clicking and motion tests at up to 8,000 reports per second. During activation,
releasing the last held key, button or touch now wakes the sender immediately.
While sharing, Keyhopper sends each available batch without a batching timer.
For lower network delay, compare `keyhopper --bench` using your usual SSH host
and a verified LAN address for the same desktop.

The following historical Python results came from 300 SSH pings between two
laptops on Wi-Fi with a direct Tailscale connection. Half a round trip estimates
transport time. It excludes capture, device creation, injection and display.
The Blood receiver skips the 200 ms discovery delay for an empty benchmark
session. New virtual devices keep the delay for desktop discovery. Repeat activations skip it.

| | One way (≈ round trip ÷ 2) |
| --- | --- |
| Typical (p50) | ~1.0 ms |
| p95 | ~2.3 ms |
| p99 | ~6 ms |
| Worst spike | ~20 ms |
| Starting a session | ~0.3 s |

For comparison, a USB keyboard adds roughly 4–8 ms. If Tailscale falls back
to a DERP relay (the machines can't reach each other directly), expect an extra
20–80 ms.

## Development

The Blood sources in `src/` implement the CLI, SSH protocol, event processing,
device selection and lifecycle on every system. Each backend provides the same
small C interface: `src/linux.c` bridges evdev and uinput, `src/macos.c` uses
an event tap, and `src/windows.c` uses low-level hooks and `SendInput`.
`src/posix.c` holds processes, locks and streams for Linux and macOS, and
`src/input.h` the key tables and touchpad handling for macOS and Windows.

- `make check` runs Blood checks, lint and unit tests.
- `make test-native` tests the C backends without input devices. On Windows,
  build and run `tests/windows.c` as shown in `.github/workflows/ci.yml`.
- `make test` adds isolated SSH integration and interoperability tests.
- `make benchmark` compares both executables against Python revision `a215330`.
- `make benchmark-power` measures sender and SSH activity over isolated
  loopback TCP with socat. Set `KH_COMPARE` as below to compare builds.
- `make benchmark-input` tests continuous input over SSH with 1 ms of delay
  each way. It needs socat and the same network isolation tools as
  `make benchmark-delay`. Set `KH_COMPARE` to a directory containing an
  earlier pair of persistent executables to alternate builds.

Integration tests and benchmarks also need Python 3, Git history containing
that revision, Bubblewrap with user namespaces, a C compiler, and OpenSSH
client and server binaries. They use disposable keys, local pipes and a
private `/dev` containing synthetic inputs.

The transport experiments use temporary listeners confined to a loopback-only
network namespace. Run `make benchmark-transports` with OpenSSL and a TLS-enabled
socat. `make benchmark-delay` also needs iproute2, unshare, nested user namespaces
and kernel netem support. Neither command changes host network settings.

## Limitations

- Switching is by hotkey only; moving the cursor off the edge of the screen does not switch machines.
- Touchscreens stay on the sender.
- Nothing on screen says where your keyboard is, apart from the notification.
- Caps Lock LED and clipboard are not synced.
- One direction per session (run the sender on the other machine to go the other way).
- If the receiver's screen is locked, keys go to its lock screen.

For edge switching or clipboard sharing, look at
[lan-mouse](https://github.com/feschber/lan-mouse) or
[Deskflow](https://github.com/deskflow/deskflow).

## How it works

1. `keyhopper` finds every keyboard (any device with a full set of letter
   keys), touchpad and mouse, and reads each one's capabilities: keys,
   axes and their ranges, and properties such as "this is a clickpad".
2. It starts `keyhopper-recv` on the receiver over SSH and sends those
   descriptions. The receiver creates a matching virtual device for each
   one through `/dev/uinput`. Its compositor (and libinput) treats them
   like devices plugged into the receiver, so touchpad gestures, scrolling
   and acceleration use the receiver's settings.
3. The sender waits until no key, button or finger is down, then takes an
   exclusive grab (`EVIOCGRAB`) so its own compositor stops seeing them.
4. Every input event is forwarded as is, 10 bytes each, batched per read.
   Keyboard autorepeat is dropped; the receiver repeats keys on its own.
5. Super + Ctrl + K or a second launch returns control locally. The receiver
   releases held inputs when parking and removes virtual devices on exit.
   A transport failure can trigger the configured alternate route. An input
   queue overflow always stops sharing to avoid replaying stale input.

## License

MIT
