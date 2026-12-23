#!/usr/bin/env python3
"""Unit & contract verification for W5 Maliit IME bounds and privacy isolation."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
INC = REPO / 'native/ime'

TEST_C = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "maliit-bounds.h"

static void test_utf8_bounds(void) {
    assert(sd_ime_utf8_bound_len(NULL, 16) == 0);
    assert(sd_ime_utf8_bound_len("hello", 0) == 0);
    assert(sd_ime_utf8_bound_len("hello", 16) == 5);

    /* Multi-byte UTF-8 ("中" = 3 bytes: E4 B8 AD): never split mid-codepoint */
    const char *cjk = "中文测试"; /* 12 bytes */
    assert(sd_ime_utf8_bound_len(cjk, 12) == 12);
    assert(sd_ime_utf8_bound_len(cjk, 11) == 9);
    assert(sd_ime_utf8_bound_len(cjk, 10) == 9);
    assert(sd_ime_utf8_bound_len(cjk, 9) == 9);
    assert(sd_ime_utf8_bound_len(cjk, 2) == 0);

    /* 4-byte emoji ("🚀" = F0 9F 9A 80) */
    const char *emoji = "a🚀b"; /* 1 + 4 + 1 = 6 bytes */
    assert(sd_ime_utf8_bound_len(emoji, 6) == 6);
    assert(sd_ime_utf8_bound_len(emoji, 5) == 5);
    assert(sd_ime_utf8_bound_len(emoji, 4) == 1);
    assert(sd_ime_utf8_bound_len(emoji, 2) == 1);

    /* Oversized > 16 KiB payload is capped cleanly at <= SD_IME_MAX_TEXT_BYTES */
    size_t big_n = SD_IME_MAX_TEXT_BYTES + 1024;
    char *big = (char *)malloc(big_n + 1);
    assert(big != NULL);
    for (size_t i = 0; i + 3 <= big_n; i += 3) {
        big[i] = (char)0xE4;
        big[i + 1] = (char)0xB8;
        big[i + 2] = (char)0xAD;
    }
    big[big_n] = '\0';
    size_t bounded = sd_ime_utf8_bound_len(big, SD_IME_MAX_TEXT_BYTES);
    assert(bounded <= SD_IME_MAX_TEXT_BYTES);
    assert(bounded % 3 == 0);
    assert(bounded == (SD_IME_MAX_TEXT_BYTES / 3) * 3);
    free(big);
}

static void test_focus_and_selection_gates(void) {
    assert(sd_ime_should_accept_incoming(1, 0) == 1);
    assert(sd_ime_should_accept_incoming(0, 0) == 0);
    assert(sd_ime_should_accept_incoming(1, 1) == 0);
    assert(sd_ime_should_accept_incoming(0, 2) == 0);

    /* Surrounding text / selection NEVER leaked when unfocused, hidden (password), or resetting */
    assert(sd_ime_should_expose_selection(1, 0, 0, "secret", 0, 6) == 1);
    assert(sd_ime_should_expose_selection(0, 0, 0, "secret", 0, 6) == 0);
    assert(sd_ime_should_expose_selection(1, 1, 0, "secret", 0, 6) == 0);
    assert(sd_ime_should_expose_selection(1, 0, 1, "secret", 0, 6) == 0);
    assert(sd_ime_should_expose_selection(1, 0, 0, "secret", 3, 3) == 0);
    assert(sd_ime_should_expose_selection(1, 0, 0, NULL, 0, 6) == 0);
}

int main(void) {
    test_utf8_bounds();
    test_focus_and_selection_gates();
    printf("MALIIT_CONTRACT_C=PASS|max_text=%u|utf8_safe=ok|focus_gate=ok|privacy_gate=ok\n",
           SD_IME_MAX_TEXT_BYTES);
    return 0;
}
'''


def main() -> int:
    cc = os.environ.get('CC', 'cc')
    with tempfile.TemporaryDirectory(prefix='sd-maliit-contract-') as td:
        work = Path(td)
        src = work / 'test_maliit.c'
        exe = work / 'test_maliit'
        src.write_text(TEST_C, encoding='utf-8')
        subprocess.run(
            [cc, '-O2', '-Wall', '-Wextra', '-Werror', f'-I{INC}', str(src), '-o', str(exe)],
            check=True,
        )
        res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
        print(res.stdout.strip())
        assert 'MALIIT_CONTRACT_C=PASS' in res.stdout, res.stdout
    return 0


if __name__ == '__main__':
    sys.exit(main())
