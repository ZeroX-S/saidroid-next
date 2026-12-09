#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Hardware-generic Sailfish OS Vulkan WSI bridge (VK_KHR_android_surface -> VK_KHR_wayland_surface).
 * Zero link-time dependency on libvulkan.so.1; degrades gracefully to
 * VK_ERROR_INCOMPATIBLE_DRIVER when host lacks a Wayland Vulkan ICD so
 * Android games/engines fall back cleanly to OpenGL ES 3.2. */

enum {
    SD_VK_SUCCESS = 0,
    SD_VK_INCOMPLETE = 5,
    SD_VK_ERROR_OUT_OF_HOST_MEMORY = -1,
    SD_VK_ERROR_EXTENSION_NOT_PRESENT = -7,
    SD_VK_ERROR_INCOMPATIBLE_DRIVER = -9,
    SD_VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR = 1000006000,
    SD_VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR = 1000008000,
};

struct sd_vk_extension_properties {
    char extensionName[256];
    uint32_t specVersion;
};

struct sd_vk_instance_create_info {
    int32_t sType;
    const void *pNext;
    uint32_t flags;
    const void *pApplicationInfo;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
};

struct sd_vk_android_surface_create_info {
    int32_t sType;
    const void *pNext;
    uint32_t flags;
    void *window;
};

struct sd_vk_wayland_surface_create_info {
    int32_t sType;
    const void *pNext;
    uint32_t flags;
    void *display;
    void *surface;
};

typedef void *(*vk_get_instance_proc_addr_fn)(void *instance, const char *pName);
typedef int32_t (*vk_enum_ext_fn)(const char *pLayerName, uint32_t *pPropertyCount,
                                  struct sd_vk_extension_properties *pProperties);
typedef int32_t (*vk_create_instance_fn)(const struct sd_vk_instance_create_info *pCreateInfo,
                                         const void *pAllocator, void **pInstance);
typedef int32_t (*vk_create_wayland_surface_fn)(void *instance,
                                                const struct sd_vk_wayland_surface_create_info *pCreateInfo,
                                                const void *pAllocator, uint64_t *pSurface);

static pthread_once_t g_vk_once = PTHREAD_ONCE_INIT;
static void *g_vk_lib = NULL;
static vk_get_instance_proc_addr_fn g_vk_get_proc = NULL;
static vk_enum_ext_fn g_vk_enum_ext = NULL;
static vk_create_instance_fn g_vk_create_instance = NULL;
static int g_vk_available = 0;
static int g_vk_wayland_wsi = 0;
static char g_vk_status[160] = "unprobed";

static void probe_vulkan_host(void) {
    const char *disabled = getenv("SAILDROID_DISABLE_VULKAN");
    if (disabled && disabled[0] == '1') {
        snprintf(g_vk_status, sizeof(g_vk_status), "disabled-by-env");
        return;
    }

    const char *override = getenv("SAILDROID_VULKAN_LIB");
    const char *candidates[4];
    int n = 0;
    if (override && *override) candidates[n++] = override;
    candidates[n++] = "libvulkan.so.1";
    candidates[n++] = "/usr/lib64/libvulkan.so.1";
    candidates[n++] = "/usr/lib/aarch64-linux-gnu/libvulkan.so.1";

    for (int i = 0; i < n && !g_vk_lib; ++i) {
        g_vk_lib = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
    }
    if (!g_vk_lib) {
        snprintf(g_vk_status, sizeof(g_vk_status), "unavailable (no host libvulkan.so.1; GLES 3.2 fallback)");
        return;
    }

    g_vk_get_proc = (vk_get_instance_proc_addr_fn)dlsym(g_vk_lib, "vkGetInstanceProcAddr");
    g_vk_enum_ext = (vk_enum_ext_fn)dlsym(g_vk_lib, "vkEnumerateInstanceExtensionProperties");
    g_vk_create_instance = (vk_create_instance_fn)dlsym(g_vk_lib, "vkCreateInstance");
    if (!g_vk_get_proc) {
        snprintf(g_vk_status, sizeof(g_vk_status), "unavailable (missing vkGetInstanceProcAddr)");
        return;
    }
    if (!g_vk_enum_ext) {
        g_vk_enum_ext = (vk_enum_ext_fn)g_vk_get_proc(NULL, "vkEnumerateInstanceExtensionProperties");
    }
    if (!g_vk_create_instance) {
        g_vk_create_instance = (vk_create_instance_fn)g_vk_get_proc(NULL, "vkCreateInstance");
    }
    if (!g_vk_enum_ext || !g_vk_create_instance) {
        snprintf(g_vk_status, sizeof(g_vk_status), "unavailable (incomplete Vulkan loader)");
        return;
    }

    uint32_t count = 0;
    if (g_vk_enum_ext(NULL, &count, NULL) == SD_VK_SUCCESS && count > 0 && count < 1024) {
        struct sd_vk_extension_properties *props =
            (struct sd_vk_extension_properties *)calloc(count, sizeof(*props));
        if (props) {
            if (g_vk_enum_ext(NULL, &count, props) == SD_VK_SUCCESS) {
                for (uint32_t i = 0; i < count; ++i) {
                    if (strcmp(props[i].extensionName, "VK_KHR_wayland_surface") == 0) {
                        g_vk_wayland_wsi = 1;
                        break;
                    }
                }
            }
            free(props);
        }
    }

    g_vk_available = g_vk_wayland_wsi ? 1 : 0;
    snprintf(g_vk_status, sizeof(g_vk_status),
             g_vk_available ? "available (Wayland WSI -> VK_KHR_android_surface)"
                            : "loader-only (no VK_KHR_wayland_surface; GLES 3.2 fallback)");
}

int sd_vulkan_available(void) {
    pthread_once(&g_vk_once, probe_vulkan_host);
    return g_vk_available;
}

const char *sd_vulkan_status(void) {
    pthread_once(&g_vk_once, probe_vulkan_host);
    return g_vk_status;
}

int32_t bionic_vkEnumerateInstanceExtensionProperties(
    const char *pLayerName, uint32_t *pPropertyCount,
    struct sd_vk_extension_properties *pProperties) {
    pthread_once(&g_vk_once, probe_vulkan_host);
    if (!pPropertyCount) return SD_VK_ERROR_INCOMPATIBLE_DRIVER;
    if (!g_vk_enum_ext) {
        *pPropertyCount = 0;
        return SD_VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    if (!g_vk_wayland_wsi || pLayerName != NULL) {
        return g_vk_enum_ext(pLayerName, pPropertyCount, pProperties);
    }

    uint32_t host_count = 0;
    int32_t rc = g_vk_enum_ext(NULL, &host_count, NULL);
    if (rc != SD_VK_SUCCESS) return rc;

    if (!pProperties) {
        *pPropertyCount = host_count + 1;
        return SD_VK_SUCCESS;
    }

    uint32_t cap = *pPropertyCount;
    uint32_t query = cap < host_count ? cap : host_count;
    rc = g_vk_enum_ext(NULL, &query, pProperties);
    if (rc != SD_VK_SUCCESS && rc != SD_VK_INCOMPLETE) return rc;

    int already_has_android = 0;
    for (uint32_t i = 0; i < query; ++i) {
        if (strcmp(pProperties[i].extensionName, "VK_KHR_android_surface") == 0) {
            already_has_android = 1;
            break;
        }
    }
    if (already_has_android) {
        *pPropertyCount = query;
        return rc;
    }
    if (cap > query) {
        memset(&pProperties[query], 0, sizeof(pProperties[query]));
        snprintf(pProperties[query].extensionName, sizeof(pProperties[query].extensionName),
                 "VK_KHR_android_surface");
        pProperties[query].specVersion = 6;
        *pPropertyCount = query + 1;
        return (cap >= host_count + 1) ? SD_VK_SUCCESS : SD_VK_INCOMPLETE;
    }
    *pPropertyCount = query;
    return SD_VK_INCOMPLETE;
}

int32_t bionic_vkCreateInstance(const struct sd_vk_instance_create_info *pCreateInfo,
                                const void *pAllocator, void **pInstance) {
    pthread_once(&g_vk_once, probe_vulkan_host);
    if (!g_vk_create_instance || !g_vk_available) {
        return SD_VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    if (!pCreateInfo || pCreateInfo->enabledExtensionCount == 0 || !pCreateInfo->ppEnabledExtensionNames) {
        return g_vk_create_instance(pCreateInfo, pAllocator, pInstance);
    }

    struct sd_vk_instance_create_info copy = *pCreateInfo;
    const char **exts = (const char **)calloc(copy.enabledExtensionCount, sizeof(char *));
    if (!exts) return SD_VK_ERROR_OUT_OF_HOST_MEMORY;

    uint32_t out_n = 0;
    int has_wayland = 0;
    for (uint32_t i = 0; i < copy.enabledExtensionCount; ++i) {
        const char *name = copy.ppEnabledExtensionNames[i];
        if (!name) continue;
        if (strcmp(name, "VK_KHR_android_surface") == 0) {
            if (!has_wayland) {
                exts[out_n++] = "VK_KHR_wayland_surface";
                has_wayland = 1;
            }
        } else if (strcmp(name, "VK_KHR_wayland_surface") == 0) {
            if (!has_wayland) {
                exts[out_n++] = name;
                has_wayland = 1;
            }
        } else {
            exts[out_n++] = name;
        }
    }
    copy.enabledExtensionCount = out_n;
    copy.ppEnabledExtensionNames = exts;

    int32_t rc = g_vk_create_instance(&copy, pAllocator, pInstance);
    free(exts);
    return rc;
}

int32_t bionic_vkCreateAndroidSurfaceKHR(void *instance,
                                         const struct sd_vk_android_surface_create_info *pCreateInfo,
                                         const void *pAllocator, uint64_t *pSurface) {
    pthread_once(&g_vk_once, probe_vulkan_host);
    if (!g_vk_get_proc || !g_vk_available || !instance || !pCreateInfo || !pSurface) {
        return SD_VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    vk_create_wayland_surface_fn create_wl =
        (vk_create_wayland_surface_fn)g_vk_get_proc(instance, "vkCreateWaylandSurfaceKHR");
    if (!create_wl) return SD_VK_ERROR_EXTENSION_NOT_PRESENT;

    typedef void *(*gpu_display_fn)(void);
    typedef void *(*gpu_wl_surface_fn)(int);
    typedef int (*identify_fn)(void *);
    gpu_display_fn get_dpy = (gpu_display_fn)dlsym(RTLD_DEFAULT, "sd_window_gpu_display");
    gpu_wl_surface_fn get_surf = (gpu_wl_surface_fn)dlsym(RTLD_DEFAULT, "sd_window_gpu_wl_surface");
    identify_fn identify = (identify_fn)dlsym(RTLD_DEFAULT, "sd_hwui_identify_window");
    if (!get_dpy || !get_surf) return SD_VK_ERROR_INCOMPATIBLE_DRIVER;

    void *wl_dpy = get_dpy();
    int id = (identify && pCreateInfo->window) ? identify(pCreateInfo->window) : 0;
    void *wl_surf = get_surf(id);
    if (!wl_dpy || !wl_surf) return SD_VK_ERROR_INCOMPATIBLE_DRIVER;

    struct sd_vk_wayland_surface_create_info wl_info;
    wl_info.sType = SD_VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR;
    wl_info.pNext = pCreateInfo->pNext;
    wl_info.flags = 0;
    wl_info.display = wl_dpy;
    wl_info.surface = wl_surf;
    int32_t rc = create_wl(instance, &wl_info, pAllocator, pSurface);
    if (rc == SD_VK_SUCCESS) {
        typedef void (*presented_fn)(void);
        presented_fn notify_presented = (presented_fn)dlsym(RTLD_DEFAULT, "sd_window_gpu_presented");
        if (notify_presented) notify_presented();
    }
    return rc;
}

void *bionic_vkGetInstanceProcAddr(void *instance, const char *pName) {
    pthread_once(&g_vk_once, probe_vulkan_host);
    if (!pName) return NULL;
    if (strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0) {
        return (void *)bionic_vkEnumerateInstanceExtensionProperties;
    }
    if (strcmp(pName, "vkCreateInstance") == 0) {
        return (void *)bionic_vkCreateInstance;
    }
    if (strcmp(pName, "vkCreateAndroidSurfaceKHR") == 0) {
        return g_vk_available ? (void *)bionic_vkCreateAndroidSurfaceKHR : NULL;
    }
    if (!g_vk_get_proc) return NULL;
    return g_vk_get_proc(instance, pName);
}

void *sd_vulkan_get_instance_proc_addr(void *instance, const char *pName) {
    return bionic_vkGetInstanceProcAddr(instance, pName);
}
