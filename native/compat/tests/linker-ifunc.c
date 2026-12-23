/* AArch64 guest DSO. Local references generate IRELATIVE, while the exported
 * IFUNCs exercise dlsym and named relocations from another DSO. */
#include <stdint.h>
#include <sys/auxv.h>
#include <sys/ifunc.h>

typedef int (*function)(void);
extern int fixture_text_rx(const void *address);

static int value = 37;
static int *volatile relocated = &value;

static int zero_impl(void) { return 19; }
static int caps_impl(void) { return value; }
static int bad_impl(void) { return -1; }

static function resolve_zero(void)
{
    return zero_impl;
}

static function resolve_caps(uint64_t hwcap, const __ifunc_arg_t *arg)
{
    if (!(hwcap & (1ULL << 62)) || !arg || arg->_size < 24 ||
        arg->_hwcap != getauxval(AT_HWCAP) || arg->_hwcap2 != getauxval(AT_HWCAP2) ||
        hwcap != (arg->_hwcap | (1ULL << 62)) ||
        relocated != &value || *relocated != 37 || !fixture_text_rx(resolve_caps))
        return bad_impl;
    return caps_impl;
}

static int local_zero(void) __attribute__((ifunc("resolve_zero")));
static int local_caps(void) __attribute__((ifunc("resolve_caps")));
int fixture_zero(void) __attribute__((ifunc("resolve_zero")));
int fixture_caps(void) __attribute__((ifunc("resolve_caps")));

function const fixture_slots[] = {local_zero, local_caps};

int fixture_plt(void) { return local_zero() + local_caps(); }
