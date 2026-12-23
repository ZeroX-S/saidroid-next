#pragma once

#include <stddef.h>

/* Both seccomp backends pass normalized absolute names. These checks must
 * also work in SIGSYS, without initializing the sandbox or taking locks. */
__attribute__((visibility("hidden")))
int sd_sandbox_data_ancestor(const char *norm, size_t len);
int sd_sandbox_check_normalized_async(const char *norm, size_t len, int is_write);
