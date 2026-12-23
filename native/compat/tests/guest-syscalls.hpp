#pragma once

#include <cerrno>
#include <sys/syscall.h>

extern "C" long bionic_syscall(long, ...);

// When selected, the issuing PC belongs to an actual translated DSO.
using GuestCall = long (*)(long, long, long, long, long, long);
static GuestCall guest_call;
// Issue the instruction from the fixture itself, outside the libc allow ranges.
static long direct(long nr, long a = 0, long b = 0, long c = 0, long d = 0, long e = 0) {
    long rc;
    if (guest_call) {
        rc = guest_call(nr, a, b, c, d, e);
    } else {
#if defined(__aarch64__)
        register long x0 asm("x0") = a, x1 asm("x1") = b, x2 asm("x2") = c;
        register long x3 asm("x3") = d, x4 asm("x4") = e, x8 asm("x8") = nr;
        asm volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x8)
                     : "memory", "cc");
        rc = x0;
#elif defined(__x86_64__)
        register long r10 asm("r10") = d, r8 asm("r8") = e;
        asm volatile("syscall" : "=a"(rc) : "a"(nr), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8)
                     : "memory", "rcx", "r11", "cc");
#endif
    }
    if (rc < 0 && rc >= -4095) {
        errno = -rc;
        return -1;
    }
    return rc;
}

static long call(bool raw, long nr, long a, long b, long c, long d = 0, long e = 0) {
    return raw ? direct(nr, a, b, c, d, e) : bionic_syscall(nr, a, b, c, d, e, 0L);
}
