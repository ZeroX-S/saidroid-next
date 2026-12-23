#pragma once

/* Both bounds are 4 GiB aligned. Classic BPF needs only the high IP word. */
#define SD_GUEST_EXEC_LO 0x2000000000ULL
#define SD_GUEST_EXEC_HI 0x2800000000ULL
#define SD_SECCOMP_TRAP_DATA 0x5344U
#define SD_INLINE_USE_SIGSYS (-1)
