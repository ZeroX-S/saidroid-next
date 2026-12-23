#!/usr/bin/env python3
"""Unit & contract verification for W4a Frame Grant state machine (sdframegrant.c)."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
SRC = REPO / 'native/window/sdframegrant.c'
INC = REPO / 'native/window'

TEST_C = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "sdframegrant.h"

static void test_idle_armed_granted_cycle(void) {
    struct sd_frame_grant fg;
    struct sd_frame_grant_decision d;
    sd_fg_init(&fg);

    assert(fg.state == SD_FG_IDLE);
    assert(sd_fg_next_timeout_ms(&fg, 1000000LL, 0, 60000) == -1);

    /* Idle with no request -> 0 Hz, no arm, no synthetic, infinite poll */
    sd_fg_decide(&fg, 1000000LL, 0, 60000, &d);
    assert(!d.arm_cb && !d.cancel_cb && !d.grant_synthetic);
    assert(fg.state == SD_FG_IDLE);
    assert(sd_fg_next_timeout_ms(&fg, 1000000LL, 0, 60000) == -1);

    /* Request frame -> IDLE -> ARMED */
    assert(sd_fg_request(&fg) == 1);
    assert(sd_fg_request(&fg) == 0); /* coalesced duplicate */
    sd_fg_decide(&fg, 2000000LL, 0, 60000, &d);
    assert(d.arm_cb == 1 && !d.cancel_cb && !d.grant_synthetic);
    assert(fg.state == SD_FG_ARMED);
    assert(fg.host_arms == 1);

    /* Watchdog timeout for 60Hz is 3*16.67ms = 50ms */
    int tms = sd_fg_next_timeout_ms(&fg, 2000000LL, 0, 60000);
    assert(tms == 50);

    /* Host callback arrives -> ARMED -> GRANTED -> dispatch -> IDLE */
    assert(sd_fg_on_host_callback(&fg) == 1);
    assert(fg.state == SD_FG_GRANTED);
    assert(fg.host_grants == 1);
    sd_fg_on_grant_dispatched(&fg);
    assert(fg.state == SD_FG_IDLE);
    assert(sd_fg_next_timeout_ms(&fg, 18000000LL, 0, 60000) == -1);

    /* No re-arm without new requestFrame() */
    sd_fg_decide(&fg, 35000000LL, 0, 60000, &d);
    assert(!d.arm_cb && !d.grant_synthetic);
    assert(fg.state == SD_FG_IDLE);
}

static void test_quiesce_zero_hz_and_resume(void) {
    struct sd_frame_grant fg;
    struct sd_frame_grant_decision d;
    sd_fg_init(&fg);

    /* Arm a foreground frame */
    sd_fg_request(&fg);
    sd_fg_decide(&fg, 10000000LL, 0, 60000, &d);
    assert(d.arm_cb && fg.state == SD_FG_ARMED);

    /* Transition to soft background -> cancels callback and allows at most 1 drain */
    assert(sd_fg_set_quiesce(&fg, SD_FG_QUIESCE_BACKGROUND) == 1);
    assert(fg.state == SD_FG_QUIESCED);
    sd_fg_decide(&fg, 15000000LL, 0, 60000, &d);
    assert(d.cancel_cb == 1);
    assert(d.grant_synthetic == 1 && strcmp(d.source, "quiesce-drain") == 0);
    assert(fg.quiesce_drains == 1);

    /* Subsequent requests while quiesced MUST NOT trigger 30 Hz synthetic wakeups */
    for (int i = 0; i < 10; i++) {
        assert(sd_fg_request(&fg) == 0);
        sd_fg_decide(&fg, 20000000LL + i * 50000000LL, 0, 60000, &d);
        assert(!d.arm_cb && !d.grant_synthetic && !d.cancel_cb);
        assert(sd_fg_next_timeout_ms(&fg, 20000000LL + i * 50000000LL, 0, 60000) == -1);
    }
    assert(fg.quiesce_drains == 1);

    /* Resume to foreground -> pending request remembered and immediately arms! */
    assert(sd_fg_set_quiesce(&fg, 0) == 1);
    assert(fg.state == SD_FG_IDLE);
    sd_fg_decide(&fg, 600000000LL, 0, 60000, &d);
    assert(d.arm_cb == 1 && !d.grant_synthetic);
    assert(fg.state == SD_FG_ARMED);

    /* Hard quiesce (screen off / static Cover) -> cancels callback with 0 drain */
    assert(sd_fg_set_quiesce(&fg, SD_FG_QUIESCE_SCREEN_OFF) == 1);
    assert(fg.state == SD_FG_QUIESCED);
    sd_fg_decide(&fg, 605000000LL, 0, 60000, &d);
    assert(d.cancel_cb == 1 && !d.grant_synthetic);
    assert(sd_fg_next_timeout_ms(&fg, 605000000LL, 0, 60000) == -1);

    /* Late callback while quiesced is suppressed */
    assert(sd_fg_on_host_callback(&fg) == 0);
    assert(fg.state == SD_FG_QUIESCED);

    /* Static Cover quiesce also stays 0 Hz */
    sd_fg_set_quiesce(&fg, SD_FG_QUIESCE_BACKGROUND | SD_FG_QUIESCE_COVER);
    sd_fg_request(&fg);
    sd_fg_decide(&fg, 700000000LL, 0, 60000, &d);
    assert(!d.arm_cb && !d.grant_synthetic);
    assert(sd_fg_next_timeout_ms(&fg, 700000000LL, 0, 60000) == -1);
}

static void test_controlled_watchdog_and_startup(void) {
    struct sd_frame_grant fg;
    struct sd_frame_grant_decision d;
    sd_fg_init(&fg);

    /* Unmapped hardware startup pacing */
    sd_fg_request(&fg);
    sd_fg_decide(&fg, 1000000LL, 1, 60000, &d);
    assert(d.grant_synthetic && !d.is_watchdog && strcmp(d.source, "startup") == 0);
    sd_fg_on_grant_dispatched(&fg);
    assert(fg.state == SD_FG_IDLE);

    /* Second startup request paced at ~16.67ms */
    sd_fg_request(&fg);
    sd_fg_decide(&fg, 5000000LL, 1, 60000, &d);
    assert(!d.grant_synthetic);
    int wait_ms = sd_fg_next_timeout_ms(&fg, 5000000LL, 1, 60000);
    assert(wait_ms >= 12 && wait_ms <= 14);
    sd_fg_decide(&fg, 20000000LL, 1, 60000, &d);
    assert(d.grant_synthetic && strcmp(d.source, "startup") == 0);
    sd_fg_on_grant_dispatched(&fg);

    /* Foreground watchdog only fires when ARMED and exceeds threshold */
    assert(sd_fg_watchdog_ns(0) == 48000000LL);
    assert(sd_fg_watchdog_ns(60000) == 50000000LL);
    assert(sd_fg_watchdog_ns(90000) == 48000000LL);
    assert(sd_fg_watchdog_ns(30000) == 100000000LL);

    sd_fg_request(&fg);
    sd_fg_decide(&fg, 100000000LL, 0, 60000, &d);
    assert(d.arm_cb && fg.state == SD_FG_ARMED);

    /* At +49ms: still armed, watchdog not fired */
    sd_fg_decide(&fg, 149000000LL, 0, 60000, &d);
    assert(!d.cancel_cb && !d.grant_synthetic);
    assert(fg.watchdog_fires == 0);

    /* At +50ms: controlled single recovery grant */
    sd_fg_decide(&fg, 150000000LL, 0, 60000, &d);
    assert(d.cancel_cb == 1 && d.grant_synthetic == 1 && d.is_watchdog == 1);
    assert(strcmp(d.source, "wayland-timeout") == 0);
    assert(fg.watchdog_fires == 1);
    sd_fg_on_grant_dispatched(&fg);
    assert(fg.state == SD_FG_IDLE);

    /* Watchdog never fires again when IDLE */
    sd_fg_decide(&fg, 500000000LL, 0, 60000, &d);
    assert(!d.grant_synthetic && !d.arm_cb && fg.watchdog_fires == 1);
}

int main(void) {
    test_idle_armed_granted_cycle();
    test_quiesce_zero_hz_and_resume();
    test_controlled_watchdog_and_startup();
    printf("FRAME_GRANT_C=PASS|states=4|zero_hz_idle=ok|zero_hz_quiesce=ok|watchdog=ok\n");
    return 0;
}
'''

def main() -> int:
    cc = os.environ.get('CC', 'cc')
    with tempfile.TemporaryDirectory(prefix='sd-frame-grant-') as tmp:
        tmp_dir = Path(tmp)
        harness = tmp_dir / 'test_fg.c'
        exe = tmp_dir / 'test_fg'
        harness.write_text(TEST_C, encoding='utf-8')
        subprocess.run(
            [cc, '-O2', '-Wall', '-Wextra', '-Werror', f'-I{INC}', str(harness), str(SRC), '-o', str(exe)],
            check=True,
        )
        res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
        print(res.stdout.strip())
        assert 'FRAME_GRANT_C=PASS' in res.stdout, res.stdout
    return 0

if __name__ == '__main__':
    sys.exit(main())
