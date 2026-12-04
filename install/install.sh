#!/bin/sh
# Builds key_listener, installs it and (re)starts the systemd service.
# Run as your normal user from anywhere; sudo is used where needed.
set -eu

cd "$(dirname "$0")/.."
user=$(id -un)
config_dir="${XDG_CONFIG_HOME:-$HOME/.config}/key_listener"

make
sudo make install

# Brightness keys use brightnessctl; the udev rule lets the service write the backlight.
sudo pacman -S --needed --noconfirm brightnessctl
sudo install -Dm644 install/90-backlight.rules /etc/udev/rules.d/90-backlight.rules
sudo udevadm control --reload
sudo udevadm trigger --subsystem-match=backlight --action=add

# The old version installed here; remove it so there's only one binary.
if [ -f /usr/bin/key_listener ] && ! pacman -Qo /usr/bin/key_listener >/dev/null 2>&1; then
	sudo rm -f /usr/bin/key_listener
fi

mkdir -p "$config_dir"
if [ ! -f "$config_dir/shortcuts.txt" ]; then
	cat > "$config_dir/shortcuts.txt" <<'EOF'
# KEYS: command        (reloaded automatically when saved)
# Keys: names like SUPER+SHIFT+S, PRINT, F5, or raw keycodes like 99.
# Find names with: sudo key_listener --record
# Add one interactively: sudo key_listener --add 'notify-send hello'
EOF
fi

sed "s/@USER@/$user/" install/key-listener.service |
	sudo tee /etc/systemd/system/key-listener.service >/dev/null
sudo systemctl daemon-reload
sudo systemctl enable key-listener.service
sudo systemctl restart key-listener.service

key_listener --check || true
echo "Installed. Logs: journalctl -u key-listener -f"
