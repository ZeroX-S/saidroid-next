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
g++ -std=c++17 -O2 -Wall -Wextra -Werror -o "$work/test-sched-policy" "$repo/native/host/tests/test-sched-policy.cpp" -pthread
"$work/test-sched-policy"
cat > "$work/test-thaw-signal.c" <<'EOF'
#include <assert.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
extern int64_t sd_last_thaw_mono_ms(void);
int main(void) {
  assert(sd_last_thaw_mono_ms() == 0);
  kill(getpid(), SIGCONT);
  int64_t t1 = sd_last_thaw_mono_ms();
  assert(t1 > 0);
  usleep(5000);
  kill(getpid(), SIGCONT);
  int64_t t2 = sd_last_thaw_mono_ms();
  assert(t2 >= t1);
  printf("THAW_SIGNAL=PASS|t1=%lld|t2=%lld\n", (long long)t1, (long long)t2);
  return 0;
}
EOF
gcc -O2 -Wall -Wextra -Werror -o "$work/test-thaw-signal" "$work/test-thaw-signal.c" "$repo/native/compat/runtime-signal.c" -ldl -pthread
"$work/test-thaw-signal"
cat > "$work/libexec/saildroid-app" <<'EOF'
#!/bin/sh
exit 0
EOF
chmod +x "$work/libexec/saildroid-app"
g++ -std=c++17 -O2 -Wall -Wextra -DSD_HOST_LOCALTIME_FILE="\"$work/etc/localtime\"" -o "$work/libexec/saildroid-host" "$repo/native/host/tests/manager-fixture.cpp" "$repo/native/host/host-manager.cpp" $(pkg-config --cflags --libs gio-2.0 gio-unix-2.0) -ldl -pthread
dbus-run-session -- python3 "$repo/native/host/tests/test-manager.py" "$work"
