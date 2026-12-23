/* Use the Khronos function types for both direct and eglGetProcAddress calls. */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TIMESTAMP_APIS(X) \
    X(eglGetCompositorTimingSupportedANDROID) \
    X(eglGetFrameTimestampSupportedANDROID) \
    X(eglGetNextFrameIdANDROID) \
    X(eglGetCompositorTimingANDROID) \
    X(eglGetFrameTimestampsANDROID)

#ifdef GUEST_IMPORTS
#define IMPORT(api) (void *)api,
void *const timestamp_imports[] = { TIMESTAMP_APIS(IMPORT) };
#else
#define DECLARE(api) extern __typeof__(api) bionic_##api;
TIMESTAMP_APIS(DECLARE)
DECLARE(eglGetError)
DECLARE(eglGetProcAddress)
DECLARE(eglQueryString)
DECLARE(eglSurfaceAttrib)
DECLARE(eglQuerySurface)
DECLARE(eglCreateWindowSurface)
DECLARE(eglDestroySurface)
DECLARE(eglSwapBuffers)
extern __typeof__(eglQueryString) bionic_eglQueryStringImplementationANDROID;
extern void sd_hwui_register_host(void *(*display)(void), void *(*window)(int),
                                  int (*identify)(void *), void (*presented)(void));
static int g_hwui_tag;
static void *mock_hwui_display(void) { return &g_hwui_tag; }
static void *mock_hwui_window(int id) { return id == 42 ? &g_hwui_tag : NULL; }
static int mock_hwui_identify(void *win) { return win == &g_hwui_tag ? 42 : 0; }
static void mock_hwui_presented(void) {}

static void check_strings(EGLDisplay d, int hybris, int native) {
    const char *expected;
    if (d) {
        expected = native ?
            "EGL_ANDROID_presentation_time EGL_ANDROID_image_native_buffer "
            "EGL_ANDROID_get_native_client_buffer EGL_KHR_image_base EGL_ANDROID_get_frame_timestamps_extra" :
            "EGL_ANDROID_presentation_time EGL_KHR_image_base EGL_ANDROID_get_frame_timestamps_extra";
    } else {
        expected = native && !hybris ?
            "EGL_KHR_image_base EGL_ANDROID_presentation_time EGL_ANDROID_image_native_buffer "
            "EGL_ANDROID_get_native_client_buffer" :
            "EGL_KHR_image_base EGL_ANDROID_presentation_time";
    }
    assert(!strcmp(bionic_eglQueryString(d, EGL_EXTENSIONS), expected));
    assert(!strcmp(bionic_eglQueryStringImplementationANDROID(d, EGL_EXTENSIONS), expected));
}

static void check_egl(EGLDisplay d, EGLSurface s, int width) {
    EGLint value = -1;
    /* A regular query confirms the intended host, pbuffer or vendor dispatch path. */
    assert(bionic_eglQuerySurface(d, s, EGL_WIDTH, &value) && value == width);
    assert(!bionic_eglSurfaceAttrib(d, s, EGL_TIMESTAMPS_ANDROID, EGL_TRUE));
    assert(bionic_eglGetError() == EGL_BAD_ATTRIBUTE);
    assert(bionic_eglSurfaceAttrib(d, s, EGL_TIMESTAMPS_ANDROID, EGL_FALSE));
    assert(bionic_eglGetError() == EGL_SUCCESS);
    assert(!bionic_eglQuerySurface(d, s, EGL_TIMESTAMPS_ANDROID, &value) && value == EGL_FALSE);
    assert(bionic_eglGetError() == EGL_BAD_ATTRIBUTE);
    assert(!bionic_eglQuerySurface(d, s, EGL_TIMESTAMPS_ANDROID, NULL));
    assert(bionic_eglGetError() == EGL_BAD_PARAMETER);

    PFNEGLGETFRAMETIMESTAMPSUPPORTEDANDROIDPROC probes[] = {
        bionic_eglGetCompositorTimingSupportedANDROID, bionic_eglGetFrameTimestampSupportedANDROID
    };
    const EGLint timing[] = {EGL_COMPOSITE_DEADLINE_ANDROID, EGL_COMPOSITE_INTERVAL_ANDROID};
    const EGLint frame[] = {EGL_DISPLAY_PRESENT_TIME_ANDROID, EGL_RENDERING_COMPLETE_TIME_ANDROID};
    const EGLint *keys[] = {timing, frame};
    for (int i = 0; i < 2; ++i) {
        assert(!probes[i](d, s, keys[i][0]) && bionic_eglGetError() == EGL_SUCCESS);
        assert(!probes[i](EGL_NO_DISPLAY, s, keys[i][0]) && bionic_eglGetError() == EGL_BAD_DISPLAY);
        assert(!probes[i](d, EGL_NO_SURFACE, keys[i][0]) && bionic_eglGetError() == EGL_BAD_SURFACE);
    }

    EGLuint64KHR id = UINT64_MAX;
    assert(!bionic_eglGetNextFrameIdANDROID(d, s, &id) && id == 0);
    assert(bionic_eglGetError() == EGL_BAD_SURFACE);
    assert(!bionic_eglGetNextFrameIdANDROID(d, s, NULL) && bionic_eglGetError() == EGL_BAD_SURFACE);
    EGLnsecsANDROID values[] = {1, 2, 3};
    assert(!bionic_eglGetCompositorTimingANDROID(d, s, 2, timing, values));
    assert(values[0] == -1 && values[1] == -1 && values[2] == 3);
    assert(bionic_eglGetError() == EGL_BAD_SURFACE);
    values[0] = values[1] = 0;
    assert(!bionic_eglGetFrameTimestampsANDROID(d, s, UINT64_MAX, 2, frame, values));
    assert(values[0] == -1 && values[1] == -1 && values[2] == 3);
    assert(bionic_eglGetError() == EGL_BAD_SURFACE);
    assert(!bionic_eglGetCompositorTimingANDROID(d, s, 1, NULL, NULL));
    assert(bionic_eglGetError() == EGL_BAD_SURFACE);
    assert(!bionic_eglGetFrameTimestampsANDROID(d, s, id, -1, NULL, &values[2]));
    assert(values[2] == 3 && bionic_eglGetError() == EGL_BAD_SURFACE);
}

static void check_mock(int hybris, int native) {
    void *vendor = dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL);
    assert(vendor);
    assert(!!dlsym(vendor, "hybris_egl_interface") == hybris);
    assert(!!dlsym(vendor, "sd_texture_native_image") == native);
    PFNEGLGETPROCADDRESSPROC lookup = dlsym(vendor, "eglGetProcAddress");
    assert(lookup);
#define CHECK_PROC(api) do { \
    void *trap = dlsym(vendor, #api); \
    void *proc = bionic_eglGetProcAddress(#api); \
    assert(trap && trap == (void *)lookup(#api)); \
    assert(proc != trap && proc == (void *)bionic_##api); \
} while (0);
    TIMESTAMP_APIS(CHECK_PROC)

    EGLDisplay d = &vendor;
    check_strings(d, hybris, native);
    check_strings(EGL_NO_DISPLAY, hybris, native);
    check_egl(d, &lookup, 64);
    /* Minimal API 28 ANativeWindow with no optional callbacks. Mesa wraps a
     * 1x1 pbuffer. The hybris helper registers a texture surface instead. */
    struct { int magic; void *reserved[24]; } window = {.magic = 0x5f776e64};
    EGLSurface texture = bionic_eglCreateWindowSurface(d, NULL, &window, NULL);
    assert(texture);
    check_egl(d, texture, hybris ? 96 : 1);
    assert(bionic_eglDestroySurface(d, texture));

    /* Tracked HWUI window surface: libhybris must default EGL_BUFFER_AGE_EXT
     * to 0 even after >=3 swaps (unless explicitly opted in via
     * SAILDROID_ENABLE_HYBRIS_BUFFER_AGE=1), while Mesa passes through native age. */
    sd_hwui_register_host(mock_hwui_display, mock_hwui_window, mock_hwui_identify, mock_hwui_presented);
    EGLSurface hwui = bionic_eglCreateWindowSurface(d, NULL, &g_hwui_tag, NULL);
    assert(hwui);
    const char *opt_in = getenv("SAILDROID_ENABLE_HYBRIS_BUFFER_AGE");
    const char *opt_out = getenv("SAILDROID_DISABLE_BUFFER_AGE");
    int hybris_opt_in = (opt_in && opt_in[0] == '1' && !(opt_out && opt_out[0] == '1'));
    for (int swap = 0; swap < 4; ++swap) {
        EGLint age = -1;
        assert(bionic_eglQuerySurface(d, hwui, EGL_BUFFER_AGE_EXT, &age));
        if (hybris) {
            int expected_age = (hybris_opt_in && swap >= 3) ? 3 : 0;
            assert(age == expected_age);
        } else {
            assert(age == 2);
        }
        assert(bionic_eglSwapBuffers(d, hwui));
    }
    assert(bionic_eglDestroySurface(d, hwui));
    printf("EGL_FRAME_TIMESTAMPS=PASS|hybris=%d|native_image=%d|opt_in=%d\n", hybris, native, hybris_opt_in);
}

static void check_libgui(char **args) {
    void *(*open_guest)(const char *, int) = dlsym(RTLD_DEFAULT, "bionic_dlopen");
    void *(*lookup)(void *, const char *) = dlsym(RTLD_DEFAULT, "bionic_dlsym");
    int (*address)(const void *, Dl_info *) = dlsym(RTLD_DEFAULT, "bionic_dladdr");
    assert(open_guest && lookup && address);

    /* Force real guest relocations for all five EGL symbols, independent of
     * the EGL proc table and the linker's explicit dlsym implementation. */
    void *guest = open_guest("timestamp-imports.so", RTLD_NOW);
    assert(guest);
    void *const *imports = lookup(guest, "timestamp_imports");
    Dl_info info;
    assert(imports && !dladdr(imports, &info) && address(imports, &info));
#define CHECK_IMPORT(api) assert(*imports++ == (void *)bionic_##api);
    TIMESTAMP_APIS(CHECK_IMPORT)

    void *media = open_guest("libmediandk.so", RTLD_NOW);
    assert(media);
    int (*create)(int, int, int, int, void **) = lookup(media, "AImageReader_new");
    int (*get_window)(void *, void **) = lookup(media, "AImageReader_getWindow");
    void (*destroy)(void *) = lookup(media, "AImageReader_delete");
    assert(create && get_window && destroy);
    void *reader = NULL, *win = NULL;
    assert(!create(16, 16, 1 /* RGBA_8888 */, 2, &reader) && reader);
    assert(!get_window(reader, &win) && win);

    /* API 28 ARM64 ANativeWindow::query and ::perform, as in runtime-egl-host.c. */
    int (*query)(void *, int, int *);
    int (*perform)(void *, int, ...);
    memcpy(&query, (char *)win + 144, sizeof(query));
    memcpy(&perform, (char *)win + 152, sizeof(perform));
    assert(address(query, &info) && strstr(info.dli_fname, "/libgui.so"));
    void *slots[2];
    for (int i = 0; i < 2; ++i) {
        size_t offset = strtoul(args[2 * i], NULL, 16);
        memcpy(&slots[i], (char *)info.dli_fbase + offset, sizeof(void *));
        assert(slots[i] && slots[i] == dlsym(RTLD_DEFAULT, args[2 * i + 1]));
    }
    void (*supported)(const void *) = slots[0];
    int (*enable)(void *, int) = slots[1];
    supported(NULL);
    assert(enable(NULL, 1) == -ENOSYS && enable(NULL, 0) == 0);

    enum { SUPPORTS_PRESENT = 18, ENABLE_FRAME_TIMESTAMPS = 25 };
    int present = -1;
    assert(!query(win, SUPPORTS_PRESENT, &present) && present == 0);
    /* API 28 perform() discards the result of enableFrameTimestamps. */
    assert(!perform(win, ENABLE_FRAME_TIMESTAMPS, 1));
    present = -1;
    assert(!query(win, SUPPORTS_PRESENT, &present) && present == 0);
    assert(!perform(win, ENABLE_FRAME_TIMESTAMPS, 0));
    destroy(reader);
    puts("LIBGUI_TIMESTAMPS=PASS|egl_imports=5|jump_slots=2|present=0|enable=-38|disable=0");
}

int main(int argc, char **argv) {
    if (argc == 3) check_mock(atoi(argv[1]), atoi(argv[2]));
    else if (argc == 5) check_libgui(argv + 1);
    else return 2;
    return 0;
}
#endif
