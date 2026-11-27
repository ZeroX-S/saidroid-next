#!/bin/sh
set -eu
test "$(id -u)" = 0
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
test "$root" = "$(readlink -f /home/art/current)"
install -m 644 "$root/share/permissions/org.saildroid.Permissions.conf" /etc/dbus-1/system.d/org.saildroid.Permissions.conf
install -m 644 "$root/share/permissions/saildroid-permissions.unit" /etc/systemd/system/saildroid-permissions.service
gdbus call --system --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus --method org.freedesktop.DBus.ReloadConfig
systemctl daemon-reload
systemctl enable --now saildroid-permissions.service
