#!/bin/bash
set -euo pipefail
repo=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
work=$(mktemp -d /var/tmp/saildroid-host-manager-test.XXXXXX)
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/libexec" "$work/xdg" "$work/etc"
chmod 700 "$work/xdg"
ln -sfn /usr/share/zoneinfo/Asia/Shanghai "$work/etc/localtime"
if [ "$(id -u)" = "0" ]; then
  mkdir -p /run/user/0 && chmod 700 /run/user/0
fi
export XDG_RUNTIME_DIR="$work/xdg"
g++ -std=c++17 -O2 -Wall -Wextra -Werror -rdynamic -o "$work/thread-identity" "$repo/native/host/tests/thread-identity.cpp" $(pkg-config --cflags --libs glib-2.0) -ldl -pthread
nm -D "$work/thread-identity" | grep -q ' T pthread_setname_np'
nm -D "$work/thread-identity" | grep -q ' T prctl'
"$work/thread-identity"
g++ -std=c++17 -O2 -Wall -DSD_HOST_LOCALTIME_FILE="\"$work/etc/localtime\"" -o "$work/libexec/saildroid-host" "$repo/native/host/tests/manager-fixture.cpp" "$repo/native/host/host-manager.cpp" $(pkg-config --cflags --libs gio-2.0) -ldl -pthread
dbus-run-session -- python3 "$repo/native/host/tests/test-manager.py" "$work"
