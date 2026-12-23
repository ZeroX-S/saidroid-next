/* Host side of the AArch64 IFUNC test. Inspect live permissions both inside
 * the resolver and after bionic_dlopen has applied GNU_RELRO. */
#include <assert.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int (*function)(void);

static int permissions(const void *address, const char *expected)
{
    FILE *maps = fopen("/proc/self/maps", "r");
    assert(maps);
    char line[1024], flags[5];
    unsigned long start, end;
    int ok = 0;
    while (fgets(line, sizeof(line), maps)) {
        if (sscanf(line, "%lx-%lx %4s", &start, &end, flags) == 3 &&
            (uintptr_t)address >= start && (uintptr_t)address < end) {
            ok = !strncmp(flags, expected, 3);
            break;
        }
    }
    fclose(maps);
    return ok;
}

int fixture_text_rx(const void *address)
{
    return permissions(address, "r-x");
}

int main(int argc, char **argv)
{
    assert(argc >= 6);
    void *linker = dlopen(argv[1], RTLD_NOW | RTLD_GLOBAL);
    assert(linker);
    void *(*open_guest)(const char *, int) = dlsym(linker, "bionic_dlopen");
    void *(*lookup)(void *, const char *) = dlsym(linker, "bionic_dlsym");
    int (*close_guest)(void *) = dlsym(linker, "bionic_dlclose");
    const char *(*error)(void) = dlsym(linker, "bionic_dlerror");
    assert(open_guest && lookup && close_guest && error);
    void *provider = open_guest(argv[2], RTLD_NOW);
    if (!provider) {
        fprintf(stderr, "bionic_dlopen: %s\n", error());
        return 1;
    }

    function const *slots = lookup(provider, "fixture_slots");
    assert(slots);
    uintptr_t base = (uintptr_t)slots - strtoul(argv[3], NULL, 16);
    for (int i = 4; i < argc; i++)
        assert(permissions((void *)(base + strtoul(argv[i], NULL, 16)), "r--"));
    function zero = lookup(provider, "fixture_zero");
    function caps = lookup(provider, "fixture_caps");
    assert(zero && caps && slots[0] == zero && slots[1] == caps);
    assert(zero() == 19 && caps() == 37);
    function via_plt = lookup(provider, "fixture_plt");
    assert(via_plt && via_plt() == 56);

    void *consumer = open_guest("./consumer.so", RTLD_NOW);
    assert(consumer);
    function const *absolute = lookup(consumer, "fixture_absolute");
    function (*from_got)(void) = lookup(consumer, "fixture_got");
    function jump = lookup(consumer, "fixture_jump");
    assert(absolute);
    for (int i = 0; i < 10; i++)
        assert(absolute[i] == (i % 2 ? caps : zero));
    assert(from_got && from_got() == zero && jump && jump() == 37);
    assert(lookup(consumer, "fixture_caps") == caps);
    assert(!close_guest(consumer));
    assert(!close_guest(provider));
    return 0;
}
