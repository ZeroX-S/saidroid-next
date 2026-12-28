#ifndef SAILDROID_SDHB_STATE_ABI_H
#define SAILDROID_SDHB_STATE_ABI_H
// Shared C11/C++17 ABI for SDHB v2 (SailDroid HAL Broker) wire headers and
// lock-free read-only memfd seqlock host state page (SdhbHostStatePage).
// Included identically by host C++17 saildroid-containerd and guest C11
// static saildroid-guestd so host/guest layouts can never drift.

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SDHB_MAGIC 0x42484453u        /* "SDHB" little-endian */
#define SDHB_VERSION_V1 1u
#define SDHB_VERSION_V2 2u
#define SDHB_MAX_PAYLOAD (1024u * 1024u)
#define SDHB_MAX_FDS 8

#define SDHB_STATE_MAGIC 0x53445350u  /* "SDSP" little-endian */
#define SDHB_STATE_VERSION 2u
#define SDHB_STATE_PAGE_BYTES 4096u

enum SdhbDisplayState {
  SDHB_DISP_OFF = 0,
  SDHB_DISP_DIM = 1,
  SDHB_DISP_ON = 2,
};

enum SdhbContainerPowerState {
  SDHB_PWR_AWAKE = 0,
  SDHB_PWR_DOZE = 1,
  SDHB_PWR_DOZE_EXEMPT = 2,
  SDHB_PWR_FROZEN = 3,
};

enum SdhbNetworkType {
  SDHB_NET_NONE = 0,
  SDHB_NET_WIFI = 1,
  SDHB_NET_CELLULAR = 2,
  SDHB_NET_ETHERNET = 3,
};

struct SdhbWireHeader {
  uint32_t magic;
  uint16_t version;
  uint16_t op;
  uint32_t seq;
  uint32_t payload_len;
  uint32_t display_id;
  int32_t status;
};

struct SdhbHostStatePayload {
  uint32_t display_state;          /* SdhbDisplayState */
  uint32_t tklock_locked;          /* 0=unlocked, 1=locked */
  uint32_t sfos_psm_enabled;       /* 0=off, 1=SFOS power save mode */
  uint32_t container_power_state;  /* SdhbContainerPowerState */
  int32_t battery_pct;             /* 0..100, -1 if unavailable */
  int32_t battery_status;          /* Android BATTERY_STATUS_* (1..5) */
  uint32_t ac_online;              /* 0/1 */
  uint32_t usb_online;             /* 0/1 */
  int32_t battery_temp_decic;      /* tenths of degree C (e.g. 339 = 33.9C) */
  int32_t battery_voltage_uv;      /* microvolts */
  int32_t battery_current_ua;      /* microamps */
  int32_t soc_temp_decic;          /* tenths of degree C */
  uint32_t thermal_level;          /* 0=none, 1=light, 2=moderate, 3=severe, 4=critical */
  uint32_t dark_mode;              /* 0=light, 1=dark (SFOS Ambience) */
  uint32_t network_online;         /* 0/1 */
  uint32_t network_type;           /* SdhbNetworkType */
  uint32_t clipboard_seq;          /* monotonic host clipboard generation */
  uint32_t active_audio_streams;   /* active host/guest playback streams */
  uint32_t active_nav_sessions;    /* active navigation exemptions */
  uint32_t active_wakelock_leases; /* audited guest wakelock leases */
  uint64_t updated_mono_ns;        /* CLOCK_MONOTONIC timestamp of last update */
  uint64_t freeze_count;           /* cumulative kernel cgroup.freeze entries */
  uint64_t frozen_total_ms;        /* cumulative frozen duration in ms */
};

struct SdhbHostStatePage {
  uint32_t magic;
  uint32_t version;
  uint32_t seq;       /* Seqlock counter: odd=writer active, even=stable */
  uint32_t reserved;
  struct SdhbHostStatePayload data;
  uint8_t pad[SDHB_STATE_PAGE_BYTES - 16u - sizeof(struct SdhbHostStatePayload)];
};

#ifdef __cplusplus
static_assert(sizeof(struct SdhbWireHeader) == 24, "SDHB wire header must be 24 bytes");
static_assert(sizeof(struct SdhbHostStatePage) == SDHB_STATE_PAGE_BYTES,
              "SdhbHostStatePage must be exactly one 4096-byte page");
#else
_Static_assert(sizeof(struct SdhbWireHeader) == 24, "SDHB wire header must be 24 bytes");
_Static_assert(sizeof(struct SdhbHostStatePage) == SDHB_STATE_PAGE_BYTES,
               "SdhbHostStatePage must be exactly one 4096-byte page");
#endif

static inline void sdhb_state_page_init(struct SdhbHostStatePage *page) {
  if (!page) return;
  memset(page, 0, sizeof(*page));
  page->magic = SDHB_STATE_MAGIC;
  page->version = SDHB_STATE_VERSION;
  page->data.display_state = SDHB_DISP_ON;
  page->data.battery_pct = -1;
  page->data.battery_status = 1;
  __atomic_store_n(&page->seq, 2u, __ATOMIC_RELEASE);
}

static inline void sdhb_state_page_write(struct SdhbHostStatePage *page,
                                         const struct SdhbHostStatePayload *in) {
  if (!page || !in) return;
  uint32_t s = __atomic_load_n(&page->seq, __ATOMIC_RELAXED);
  if (s & 1u) ++s;
  __atomic_store_n(&page->seq, s + 1u, __ATOMIC_RELEASE);
  __atomic_thread_fence(__ATOMIC_ACQ_REL);
  memcpy(&page->data, in, sizeof(*in));
  __atomic_thread_fence(__ATOMIC_RELEASE);
  __atomic_store_n(&page->seq, s + 2u, __ATOMIC_RELEASE);
}

static inline int sdhb_state_page_read(const struct SdhbHostStatePage *page,
                                       struct SdhbHostStatePayload *out) {
  if (!page || !out) return 0;
  if (page->magic != SDHB_STATE_MAGIC || page->version != SDHB_STATE_VERSION) return 0;
  for (int attempt = 0; attempt < 64; ++attempt) {
    uint32_t s1 = __atomic_load_n(&page->seq, __ATOMIC_ACQUIRE);
    if (s1 & 1u) continue;
    memcpy(out, &page->data, sizeof(*out));
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint32_t s2 = __atomic_load_n(&page->seq, __ATOMIC_ACQUIRE);
    if (s1 == s2) return 1;
  }
  return 0;
}

#ifdef __cplusplus
}
#endif

#endif  /* SAILDROID_SDHB_STATE_ABI_H */
