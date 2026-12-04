# Key Listener

A small daemon in C that reads keyboard events straight from `/dev/input` and runs
commands for global shortcuts. It works under any Wayland compositor, on the TTY,
and even when the compositor's own keybinds aren't available.

## Features

- Key combinations: `SUPER+SHIFT+S`, `CTRL+ALT+T`, `PRINT`, `F5`, or raw keycodes (`99`).
- Listens on every keyboard and handles hotplugged ones (USB, Bluetooth).
- Reloads the config as soon as you save it, so no restart is needed.
- Commands run in the background as your user, never as root, and get
  `WAYLAND_DISPLAY`, `HYPRLAND_INSTANCE_SIGNATURE`, `DBUS_SESSION_BUS_ADDRESS`
  and `DISPLAY` filled in automatically.
- `--add` creates a shortcut by pressing it, and `--record` shows key names.

## Install

Needs `gcc` and `make`. Run as your normal user (it uses sudo where needed):

```bash
sh install/install.sh
```

This builds `build/key_listener`, installs it to `/usr/local/bin`, creates
`~/.config/key_listener/shortcuts.txt` if missing, and installs and starts
`key-listener.service` running as your user (with the `input` group granted only
to the service).

## Creating shortcuts

The easiest way is to let it record the keys:

```bash
sudo key_listener --add '~/.scripts/printscreen.sh'
# Press the shortcut for: ~/.scripts/printscreen.sh
# Added to /home/you/.config/key_listener/shortcuts.txt:
#   SUPER+SHIFT+S: ~/.scripts/printscreen.sh
```

While recording, the keyboard is captured so the combination doesn't also trigger
your compositor's binds. Press CTRL+C to cancel.

You can also edit `~/.config/key_listener/shortcuts.txt` directly:

```text
# KEYS: command
PRINT:          ~/.scripts/printscreen.sh
SUPER+SHIFT+L:  ~/.scripts/lockscreen.sh
CTRL+ALT+T:     kitty
XF86AUDIOMUTE:  wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle
99:             notify-send "raw keycodes still work"
```

- Everything after the first `:` is run with `/bin/sh -c`, so arguments, pipes and `~` work.
- Modifiers are SUPER, CTRL, ALT and SHIFT, and they match either the left or right key.
  The match is exact: `CTRL+S` does not fire while Shift is also held.
- Key names come from `linux/input-event-codes.h` without the `KEY_` prefix and are
  case-insensitive. Run `sudo key_listener --record` and press keys to see their names.

### Hardware keys and switches

Brightness, volume, media and other laptop keys work like any other key, and so do
switches such as the lid:

```text
repeat BRIGHTNESSUP:   brightnessctl -e4 -n2 set 5%+
repeat BRIGHTNESSDOWN: brightnessctl -e4 -n2 set 5%-
repeat VOLUMEUP:       wpctl set-volume -l 1 @DEFAULT_AUDIO_SINK@ 5%+
MICMUTE:               wpctl set-mute @DEFAULT_AUDIO_SOURCE@ toggle
LID_CLOSE:             ~/.scripts/lockscreen.sh
LID_OPEN:              notify-send "welcome back"
SW_TABLET_MODE_ON:     notify-send "tablet mode"
```

- `repeat` keeps running the command while the key is held (after 400 ms, every
  80 ms). The daemon does this itself, because hotkey devices like the laptop's
  "Video Bus" don't auto-repeat.
- Switches are written `SW_<NAME>_ON` / `SW_<NAME>_OFF`; `LID_CLOSE` / `LID_OPEN` are
  aliases for the lid. They can't take modifiers.
- systemd-logind still handles the lid and the power button itself (by default the lid
  suspends and the power button powers off). Shortcuts run in addition to that.
  Change `HandleLidSwitch=` / `HandlePowerKey=` in `/etc/systemd/logind.conf` if you
  want key_listener to be the only thing reacting.
- Brightness needs `brightnessctl` and `install/90-backlight.rules`, which lets the
  service's `video` group write the backlight. `install.sh` sets up both.

Check the file for mistakes:

```bash
key_listener --check
```

(`sudo` is only needed for `--add`, `--record` and `--list-devices` because they read
`/dev/input`. To skip it, add yourself to the input group: `sudo usermod -aG input $USER`.
Note that this lets any program you run read your keystrokes.)

## Managing the service

```bash
systemctl status key-listener          # status
journalctl -u key-listener -f          # see which shortcuts fire and any config errors
sudo systemctl restart key-listener    # after reinstalling
```

## Options

```text
key_listener [-c FILE] [-d DEVICE]...   run the daemon
  -c, --config FILE   config file (default ~/.config/key_listener/shortcuts.txt)
  -d, --device PATH   only listen on PATH, e.g. /dev/input/by-path/...-event-kbd
```
