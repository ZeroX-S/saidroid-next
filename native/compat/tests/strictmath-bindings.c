#define _GNU_SOURCE
#include <dlfcn.h>
#include <link.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int value, const char *message) {
    if (!value) { fprintf(stderr, "STRICTMATH_BINDING=failed|%s\n", message); exit(1); }
}

static int lookup_readonly_dynamic(struct dl_phdr_info *info, size_t size, void *base) {
    (void)size;
    if (info->dlpi_addr != (uintptr_t)base) return 0;

    const ElfW(Phdr) *dynamic = NULL;
    for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) {
            check(!dynamic, "one PT_DYNAMIC in the actual loaded companion");
            dynamic = &info->dlpi_phdr[i];
        }
    }
    check(dynamic && dynamic->p_flags == PF_R, "loaded PT_DYNAMIC is read-only");
    const ElfW(Dyn) *entries = (const void *)(info->dlpi_addr + dynamic->p_vaddr);
    const size_t count = dynamic->p_filesz / sizeof(*entries);
    unsigned seen = 0;
    for (size_t i = 0; i < count && entries[i].d_tag != DT_NULL; ++i) {
        unsigned bit;
        switch (entries[i].d_tag) {
        case DT_GNU_HASH: bit = 1; break;
        case DT_SYMTAB: bit = 2; break;
        case DT_STRTAB: bit = 4; break;
        default: continue;
        }

        const ElfW(Addr) offset = entries[i].d_un.d_ptr;
        int mapped = 0;
        for (ElfW(Half) j = 0; j < info->dlpi_phnum; ++j) {
            const ElfW(Phdr) *load = &info->dlpi_phdr[j];
            if (load->p_type == PT_LOAD && load->p_flags == PF_R &&
                offset >= load->p_vaddr && offset - load->p_vaddr < load->p_filesz) {
                mapped = 1;
                break;
            }
        }
        check(offset && mapped, "dynamic pointer is load-relative in a read-only PT_LOAD");
        seen |= bit;
    }
    check(seen == 7, "required loaded hash, symbol and string tags exist");
    return 1;
}

int main(int argc, char **argv) {
    check(argc == 2 || (argc == 3 && !strcmp(argv[2], "--require-ro-dynamic")),
          "expected component library path and optional --require-ro-dynamic");
    void *libm = dlopen("libm.so.6", RTLD_NOW | RTLD_GLOBAL);
    check(libm != NULL, "real host libc math is available");
    double (*real_exp)(double) = dlsym(RTLD_DEFAULT, "exp");
    double (*strict_exp)(double) = dlsym(RTLD_DEFAULT, "ieee_exp");
    double (*strict_sqrt)(double) = dlsym(RTLD_DEFAULT, "ieee_sqrt");
    double (*strict_log)(double) = dlsym(RTLD_DEFAULT, "ieee_log");
    check(real_exp && strict_exp && strict_sqrt && strict_log, "actual symbols resolved");
    Dl_info host_owner = {0}, strict_owner = {0};
    check(dladdr((void *)real_exp, &host_owner) && host_owner.dli_fname,
          "host function has real mapping");
    check(dladdr((void *)strict_exp, &strict_owner) && strict_owner.dli_fname,
          "private function has real mapping");
    char *expected = realpath(argv[1], NULL), *actual = realpath(strict_owner.dli_fname, NULL);
    check(expected && actual && !strcmp(expected, actual), "private entry belongs to exact companion");
    check(strcmp(host_owner.dli_fname, strict_owner.dli_fname) != 0,
          "host libc math remains a different implementation");
    check(strict_exp(0.0) == 1.0 && strict_sqrt(4.0) == 2.0,
          "ordinary operations use correct double words");
    check(strict_log(1.0) == 0.0 && !signbit(strict_log(1.0)), "positive zero preserved");
    check(strict_sqrt(-0.0) == 0.0 && signbit(strict_sqrt(-0.0)), "negative zero preserved");
    check(isinf(strict_log(0.0)) && signbit(strict_log(0.0)), "negative infinity preserved");
    check(isnan(strict_sqrt(-1.0)), "NaN domain result preserved");
    check(real_exp(0.0) == 1.0, "host libc math remains callable");
    if (argc == 3) {
        check(dl_iterate_phdr(lookup_readonly_dynamic, strict_owner.dli_fbase) == 1,
              "native iterator exposes the unmodified companion mapping");
        printf("STRICTMATH_DYNAMIC=PASS|segment=read-only|dynamic_pointers=load-relative\n");
    }
    printf("STRICTMATH_BINDING=PASS|private_owner=%s|host_math_owner=%s|no_JNI_override=true\n",
           actual, host_owner.dli_fname);
    free(expected); free(actual); dlclose(libm);
}
