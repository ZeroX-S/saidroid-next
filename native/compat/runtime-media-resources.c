#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>

static atomic_bool reported;

void sd_media_resource_manager_init(void *proxy)
    __asm__("bionic__ZN7android10MediaCodec27ResourceManagerServiceProxy4initEv");
void sd_media_resource_manager_init(void *proxy) {
    (void)proxy;
    /* SdBinderRegistry has no media.resource_manager entry. Android leaves
     * this proxy disconnected on lookup failure and still uses real OMX.
     * Keep that state without polling the private registry on every codec. */
    if (!atomic_exchange(&reported, true))
        fputs("SDMEDIA_RESOURCE=private_registry|service=absent|wait=skipped\n", stderr);
}
