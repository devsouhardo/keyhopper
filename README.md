<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/logo-dark.svg">
    <img src="docs/logo-light.svg" alt="keyhopper" width="305">
  </picture>
</p>

Hop your keyboard and touchpad to another Linux machine with one hotkey.

Press **Super + Ctrl + K** on your laptop and everything you type, and every
swipe and click on the touchpad, goes to your desktop instead. Press it again
and they come back. It works on
Wayland (Hyprland, Sway, GNOME, KDE) and X11, because it works below the
compositor, at the Linux input layer.

```
 laptop (sender)                                     desktop (receiver)
┌──────────────────────┐   ssh (over LAN / Tailscale)   ┌──────────────────────────┐
│ keyhopper            │ ─────────────────────────────▶ │ keyhopper-recv           │
│  grabs keyboard and  │   raw evdev events,            │  virtual copies of those │
│  touchpad/mouse      │   10 bytes each                │  devices (uinput)        │
│  (evdev EVIOCGRAB)   │                                │  → compositor → app      │
└──────────────────────┘                                └──────────────────────────┘
```

- **Fast.** About 1 ms per keypress on a home network (see [Latency](#latency)).
- **No dependencies.** Two Python scripts using only the standard library. No daemon, no open port.
- **Secure.** Keys travel inside SSH; the receiver only exists while a session is connected.
- **Every key.** Super, media keys and compositor shortcuts all work. The receiver uses its own keyboard layout.
- **Real touchpad.** The receiver gets a copy of your touchpad, so tap-to-click, two-finger scroll and gestures
  work and follow the receiver's own touchpad settings. Mice work too.
- **Fails safe.** If the connection drops, the sender lets go of the keyboard; the receiver releases any keys still held.

## Install

On both machines:

```sh
git clone https://github.com/devsouhardo/keyhopper
cd keyhopper
./install.sh sender     # on the machine whose keyboard you use
./install.sh receiver   # on the machine you want to type on
```

The sender must be able to `ssh RECEIVER` without a password prompt (an SSH key,
or an agent that's available to your desktop session).

Check it works and see how fast it is:

```sh
keyhopper --bench my-desktop
```

## Bind a hotkey

`keyhopper HOST` toggles: run it once to start, again to stop. While sharing,
the sender's keyboard is grabbed, so your compositor can't see the hotkey;
keyhopper watches for **Super + Ctrl + K** itself and stops.

Use `keyhopper --keyboard-only HOST` to share just the keyboard and keep the
touchpad and mouse on the sender.

**Hyprland**

keyhopper waits for every key to be released before it takes the keyboard.
Until then the sender's Hyprland still sees the keys, so letting go of Ctrl a
moment before K fires **Super + K** (on Omarchy, the keybindings menu). The
bindings below avoid that by parking Hyprland in a submap with no other
shortcuts until keyhopper exits. Pressing the hotkey again inside it leaves the
submap, in case it ever gets stuck.

Omarchy (`~/.config/hypr/bindings.lua`):

```lua
hl.define_submap("keyhopper", function()
  hl.bind("SUPER + CTRL + K", hl.dsp.submap("reset"))  -- Hyprland won't enter an empty submap
end)
o.bind("SUPER + CTRL + K", "Type on my-desktop", function()
  hl.dispatch(hl.dsp.submap("keyhopper"))
  hl.dispatch(hl.dsp.exec_cmd([[keyhopper my-desktop; hyprctl dispatch 'hl.dsp.submap("reset")']]))
end)
```

`hyprland.conf`:

```
bind = SUPER CTRL, K, exec, keyhopper my-desktop; hyprctl dispatch submap reset
bind = SUPER CTRL, K, submap, keyhopper
submap = keyhopper
bind = SUPER CTRL, K, submap, reset
submap = reset
```

**Sway**

```
bindsym Mod4+Ctrl+k exec keyhopper my-desktop
```

On GNOME or KDE, add a custom shortcut that runs `keyhopper my-desktop`.

Update both machines together: a sender and receiver from different versions
refuse to connect and tell you which side to reinstall.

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

## Latency

Measured with `keyhopper --bench`: 300 round trips between two laptops on the
same Wi-Fi network, over Tailscale with a direct connection.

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
5. On Super + Ctrl + K, a second launch, or a dropped connection, the sender
   releases the grab, and the receiver releases any held keys and buttons
   and removes the virtual devices.

## License

MIT
