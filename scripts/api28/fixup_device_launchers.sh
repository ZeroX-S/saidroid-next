#!/bin/sh
# Fix existing Sailfish OS launcher .desktop files on device to invoke the
# active release via /home/art/current/libexec/saildroid-app, preserve
# capabilities on the API 28 saildroid-app binary, and restart
# saildroid-permissions.service so it runs from /home/art/current.
#
# Usage (run as root on the Sailfish OS device, e.g. via devel-su):
#   sh fixup_device_launchers.sh [/opt/saildroid/releases/<release>]
set -eu

RELEASE="${1:-$(readlink -f /home/art/current)}"
DESKTOP_DIR="/home/defaultuser/.local/share/applications"

if [ "$(id -u)" -ne 0 ]; then
  echo "ERROR: Must run as root." >&2
  exit 1
fi

echo "=== [1/4] Running saildroid-setup migration and updating SailDroid .desktop files ==="
if [ -f "$RELEASE/bin/saildroid-setup" ]; then
  python3 "$RELEASE/bin/saildroid-setup" migrate || true
fi

python3 - "$DESKTOP_DIR" <<'INNER_PY'
import os, pwd, re, sys
from pathlib import Path

desktop_dir = Path(sys.argv[1])
pw = pwd.getpwnam("defaultuser")
legacy_root = "/home/art/" + "api" + "29-root"
pattern = re.compile(r"^(Exec=)/opt/saildroid/releases/[^/\s]+/libexec/saildroid-app(\s|$)")

updated = 0
for path in sorted(desktop_dir.glob("org.saildroid.app.*.desktop")):
    text = path.read_text(encoding="utf-8")
    new_lines = []
    changed = False
    for line in text.splitlines():
        new_line = pattern.sub(r"\1/home/art/current/libexec/saildroid-app\2", line)
        new_line = new_line.replace(legacy_root + "/", "/home/art/current/")
        if new_line != line:
            changed = True
        new_lines.append(new_line)
    if changed:
        tmp = path.with_name(path.name + ".tmp")
        tmp.write_text("\n".join(new_lines) + "\n", encoding="utf-8")
        os.chmod(tmp, 0o644)
        os.chown(tmp, pw.pw_uid, pw.pw_gid)
        os.replace(tmp, path)
        updated += 1
        print(f"  [updated] {path.name}")
    else:
        print(f"  [ok]      {path.name}")
print(f"Updated {updated} .desktop file(s)")
INNER_PY

echo "=== [2/4] Verifying active /home/art/current symlink and saildroid-app capabilities ==="
if [ "$(readlink -f /home/art/current)" != "$(readlink -f "$RELEASE")" ]; then
  echo "WARNING: /home/art/current points to $(readlink -f /home/art/current), expected $(readlink -f "$RELEASE")" >&2
fi
setcap cap_dac_override,cap_sys_resource=ep "$RELEASE/libexec/saildroid-app"
getcap "$RELEASE/libexec/saildroid-app"

echo "=== [3/4] Reloading systemd and restarting saildroid-permissions.service ==="
systemctl daemon-reload
systemctl restart saildroid-permissions.service
sleep 1
PID="$(systemctl show -p MainPID --value saildroid-permissions.service)"
echo "saildroid-permissions.service MainPID=$PID exe=$(readlink -f "/proc/$PID/exe" 2>/dev/null || echo unknown)"

echo "=== [4/4] Verifying desktop Exec= lines ==="
grep -H "^Exec=" "$DESKTOP_DIR"/org.saildroid.app.*.desktop
