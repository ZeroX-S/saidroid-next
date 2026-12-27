#pragma once

#include <stddef.h>

/* Both seccomp backends pass normalized absolute names. These checks must
 * also work in SIGSYS, without initializing the sandbox or taking locks. */
__attribute__((visibility("hidden")))
int sd_sandbox_data_ancestor(const char *norm, size_t len);
int sd_is_restricted_dm_sysfs_path(const char *norm, size_t norm_len);
int sd_sandbox_check_normalized_async(const char *norm, size_t len, int is_write);
int sd_sandbox_shared_no_special_async(const char *norm, size_t len);
const char *sd_compat_remap_binder_path(const char *path);
