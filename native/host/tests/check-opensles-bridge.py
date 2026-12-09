#!/usr/bin/env python3
"""Verify PulseAudio/fallback OpenSL ES bridge via libsdcompat.so -> libsdhostapi.so."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

HARNESS = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef uint32_t SLuint32;
typedef int32_t SLint32;
typedef int16_t SLint16;
typedef uint16_t SLuint16;
typedef uint8_t SLuint8;
typedef SLuint32 SLboolean;
typedef SLuint32 SLresult;

typedef struct { SLuint32 a; SLuint16 b; SLuint16 c; SLuint16 d; SLuint8 e[6]; } SLInterfaceID_;
typedef const SLInterfaceID_ *SLInterfaceID;

static const SLInterfaceID_ IID_ENGINE = {0x8d97c260u, 0xddd4u, 0x11dbu, 0x958fu, {0x00,0x02,0xa5,0xd5,0xc5,0x1b}};
static const SLInterfaceID_ IID_OUTPUTMIX = {0x97750f60u, 0xddd7u, 0x11dbu, 0x92b1u, {0x00,0x02,0xa5,0xd5,0xc5,0x1b}};
static const SLInterfaceID_ IID_PLAY = {0xef0bd9c0u, 0xddd7u, 0x11dbu, 0xbf49u, {0x00,0x02,0xa5,0xd5,0xc5,0x1b}};
static const SLInterfaceID_ IID_RECORD = {0xc5657aa0u, 0xdddbu, 0x11dbu, 0x82f7u, {0x00,0x02,0xa5,0xd5,0xc5,0x1b}};
static const SLInterfaceID_ IID_VOLUME = {0x09e8ede0u, 0xdddeu, 0x11dbu, 0xb4f6u, {0x00,0x02,0xa5,0xd5,0xc5,0x1b}};
static const SLInterfaceID_ IID_BQ = {0x2bc99cc0u, 0xddd4u, 0x11dbu, 0x8d99u, {0x00,0x02,0xa5,0xd5,0xc5,0x1b}};
static const SLInterfaceID_ IID_ASBQ = {0x198e4940u, 0xc5d7u, 0x11dfu, 0xa2a6u, {0x00,0x02,0xa5,0xd5,0xc5,0x1b}};
static const SLInterfaceID_ IID_CFG = {0x89f6a7e0u, 0xbeacu, 0x11dfu, 0x8b5cu, {0x00,0x02,0xa5,0xd5,0xc5,0x1b}};
static const SLInterfaceID_ IID_AEC = {0x7b491460u, 0x8d4du, 0x11e0u, 0xbd61u, {0x00,0x02,0xa5,0xd5,0xc5,0x1b}};

typedef const struct SLObjectItf_ *const *SLObjectItf;
typedef const struct SLEngineItf_ *const *SLEngineItf;
typedef const struct SLPlayItf_ *const *SLPlayItf;
typedef const struct SLRecordItf_ *const *SLRecordItf;
typedef const struct SLBqItf_ *const *SLBqItf;
typedef const struct SLVolItf_ *const *SLVolItf;
typedef const struct SLCfgItf_ *const *SLCfgItf;

struct SLObjectItf_ {
  SLresult (*Realize)(SLObjectItf, SLboolean);
  SLresult (*Resume)(SLObjectItf, SLboolean);
  SLresult (*GetState)(SLObjectItf, SLuint32 *);
  SLresult (*GetInterface)(SLObjectItf, SLInterfaceID, void *);
  SLresult (*RegisterCallback)(SLObjectItf, void *, void *);
  void (*AbortAsyncOperation)(SLObjectItf);
  void (*Destroy)(SLObjectItf);
};
typedef struct { void *pLocator; void *pFormat; } SLDataSource;
typedef struct { void *pLocator; void *pFormat; } SLDataSink;
typedef struct {
  SLuint32 formatType, numChannels, samplesPerSec, bitsPerSample, containerSize, channelMask, endianness;
} SLDataFormat_PCM;
typedef struct { SLuint32 count, playIndex; } SLBufferQueueState;

struct SLEngineItf_ {
  void *f0, *f1;
  SLresult (*CreateAudioPlayer)(SLEngineItf, SLObjectItf *, SLDataSource *, SLDataSink *, SLuint32, const SLInterfaceID *, const SLboolean *);
  SLresult (*CreateAudioRecorder)(SLEngineItf, SLObjectItf *, SLDataSource *, SLDataSink *, SLuint32, const SLInterfaceID *, const SLboolean *);
  void *f4, *f5, *f6;
  SLresult (*CreateOutputMix)(SLEngineItf, SLObjectItf *, SLuint32, const SLInterfaceID *, const SLboolean *);
};
struct SLPlayItf_ {
  SLresult (*SetPlayState)(SLPlayItf, SLuint32);
  SLresult (*GetPlayState)(SLPlayItf, SLuint32 *);
};
struct SLRecordItf_ {
  SLresult (*SetRecordState)(SLRecordItf, SLuint32);
  SLresult (*GetRecordState)(SLRecordItf, SLuint32 *);
};
struct SLBqItf_ {
  SLresult (*Enqueue)(SLBqItf, const void *, SLuint32);
  SLresult (*Clear)(SLBqItf);
  SLresult (*GetState)(SLBqItf, SLBufferQueueState *);
  SLresult (*RegisterCallback)(SLBqItf, void (*)(SLBqItf, void *), void *);
};
struct SLVolItf_ {
  SLresult (*SetVolumeLevel)(SLVolItf, SLint16);
  SLresult (*GetVolumeLevel)(SLVolItf, SLint16 *);
};
struct SLCfgItf_ {
  SLresult (*SetConfiguration)(SLCfgItf, const uint8_t *, const void *, SLuint32);
};

static atomic_int g_play_cbs = 0;
static atomic_int g_rec_cbs = 0;
static int16_t g_pcm_out[480 * 2];
static int16_t g_pcm_in[320];

static void play_cb(SLBqItf bq, void *ctx) {
  (void)ctx;
  int n = atomic_fetch_add(&g_play_cbs, 1) + 1;
  if (n < 8) {
    // Reentrant Enqueue from inside callback (Wwise/GCloudVoice pattern)
    assert((*bq)->Enqueue(bq, g_pcm_out, sizeof(g_pcm_out)) == 0);
  }
}

static void rec_cb(SLBqItf bq, void *ctx) {
  (void)ctx;
  int n = atomic_fetch_add(&g_rec_cbs, 1) + 1;
  if (n < 6) {
    assert((*bq)->Enqueue(bq, g_pcm_in, sizeof(g_pcm_in)) == 0);
  }
}

int main(int argc, char **argv) {
  assert(argc >= 2);
  void *compat = dlopen(argv[1], RTLD_NOW | RTLD_GLOBAL);
  assert(compat != NULL);
  typedef SLresult (*create_fn)(SLObjectItf *, SLuint32, const void *, SLuint32, const SLInterfaceID *, const SLboolean *);
  create_fn slCreate = (create_fn)dlsym(compat, "bionic_slCreateEngine");
  assert(slCreate != NULL);

  SLObjectItf eng_obj = NULL;
  assert(slCreate(&eng_obj, 0, NULL, 0, NULL, NULL) == 0);
  assert(eng_obj != NULL);
  assert((*eng_obj)->Realize(eng_obj, 0) == 0);
  SLEngineItf eng = NULL;
  assert((*eng_obj)->GetInterface(eng_obj, &IID_ENGINE, &eng) == 0);
  assert(eng != NULL);

  SLObjectItf mix_obj = NULL;
  assert((*eng)->CreateOutputMix(eng, &mix_obj, 0, NULL, NULL) == 0);
  assert((*mix_obj)->Realize(mix_obj, 0) == 0);
  void *mix_itf = NULL;
  assert((*mix_obj)->GetInterface(mix_obj, &IID_OUTPUTMIX, &mix_itf) == 0 && mix_itf != NULL);

  // AudioPlayer test (Wwise / GCloudVoice playback)
  SLDataFormat_PCM pcm_out = {2, 2, 48000000, 16, 16, 3, 2};
  SLDataSource src = {NULL, &pcm_out};
  SLDataSink snk = {NULL, NULL};
  SLInterfaceID p_ids[4] = {&IID_BQ, &IID_ASBQ, &IID_VOLUME, &IID_CFG};
  SLboolean p_req[4] = {1, 1, 1, 1};
  SLObjectItf player = NULL;
  assert((*eng)->CreateAudioPlayer(eng, &player, &src, &snk, 4, p_ids, p_req) == 0);
  SLCfgItf pcfg = NULL;
  assert((*player)->GetInterface(player, &IID_CFG, &pcfg) == 0);
  int32_t stype = 3;
  assert((*pcfg)->SetConfiguration(pcfg, (const uint8_t *)"androidPlaybackStreamType", &stype, sizeof(stype)) == 0);
  assert((*player)->Realize(player, 0) == 0);
  SLPlayItf play = NULL;
  SLBqItf pbq = NULL;
  SLVolItf pvol = NULL;
  assert((*player)->GetInterface(player, &IID_PLAY, &play) == 0);
  assert((*player)->GetInterface(player, &IID_ASBQ, &pbq) == 0);
  assert((*player)->GetInterface(player, &IID_VOLUME, &pvol) == 0);
  assert((*pvol)->SetVolumeLevel(pvol, -600) == 0);
  assert((*pbq)->RegisterCallback(pbq, play_cb, NULL) == 0);
  assert((*pbq)->Enqueue(pbq, g_pcm_out, sizeof(g_pcm_out)) == 0);
  assert((*pbq)->Enqueue(pbq, g_pcm_out, sizeof(g_pcm_out)) == 0);
  assert((*play)->SetPlayState(play, 3 /* PLAYING */) == 0);

  // AudioRecorder test (GCloudVoice mic capture)
  SLDataFormat_PCM pcm_in = {2, 1, 16000000, 16, 16, 4, 2};
  SLDataSource rsrc = {NULL, NULL};
  SLDataSink rsnk = {NULL, &pcm_in};
  SLInterfaceID r_ids[3] = {&IID_ASBQ, &IID_CFG, &IID_AEC};
  SLboolean r_req[3] = {1, 1, 0};
  SLObjectItf recorder = NULL;
  assert((*eng)->CreateAudioRecorder(eng, &recorder, &rsrc, &rsnk, 3, r_ids, r_req) == 0);
  assert((*recorder)->Realize(recorder, 0) == 0);
  SLRecordItf rec = NULL;
  SLBqItf rbq = NULL;
  assert((*recorder)->GetInterface(recorder, &IID_RECORD, &rec) == 0);
  assert((*recorder)->GetInterface(recorder, &IID_ASBQ, &rbq) == 0);
  assert((*rbq)->RegisterCallback(rbq, rec_cb, NULL) == 0);
  memset(g_pcm_in, 0x5A, sizeof(g_pcm_in));
  assert((*rbq)->Enqueue(rbq, g_pcm_in, sizeof(g_pcm_in)) == 0);
  assert((*rec)->SetRecordState(rec, 3 /* RECORDING */) == 0);

  for (int i = 0; i < 100 && (atomic_load(&g_play_cbs) < 6 || atomic_load(&g_rec_cbs) < 4); ++i) {
    usleep(10000);
  }
  int pc = atomic_load(&g_play_cbs);
  int rc = atomic_load(&g_rec_cbs);
  assert(pc >= 6);
  assert(rc >= 4);

  assert((*play)->SetPlayState(play, 1 /* STOPPED */) == 0);
  assert((*pbq)->Clear(pbq) == 0);
  assert((*rec)->SetRecordState(rec, 1 /* STOPPED */) == 0);
  (*recorder)->Destroy(recorder);
  (*player)->Destroy(player);
  (*mix_obj)->Destroy(mix_obj);
  (*eng_obj)->Destroy(eng_obj);
  printf("OPENSLES_BRIDGE=PASS|play_callbacks=%d|rec_callbacks=%d|reentrant_enqueue=ok\n", pc, rc);
  return 0;
}
'''

def main():
    product = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("/tmp/sd-marble-build/product")
    compat_so = product / "libsdcompat.so"
    hostapi_so = product / "libsdhostapi.so"
    assert compat_so.is_file(), f"Missing {compat_so}"
    assert hostapi_so.is_file(), f"Missing {hostapi_so}"

    with tempfile.TemporaryDirectory(prefix="sd-opensles-test-") as td:
        td_path = Path(td)
        # Stage ANDROID_ROOT/lib/libsdhostapi.so
        (td_path / "lib").mkdir()
        os.symlink(hostapi_so, td_path / "lib/libsdhostapi.so")
        src = td_path / "test_opensles.c"
        exe = td_path / "test_opensles"
        src.write_text(HARNESS)
        subprocess.run(["gcc", "-O2", "-Wall", "-Wextra", str(src), "-ldl", "-pthread", "-o", str(exe)], check=True)
        env = dict(os.environ, ANDROID_ROOT=str(td_path))
        res = subprocess.run([str(exe), str(compat_so)], env=env, text=True, capture_output=True, timeout=15)
        if res.returncode != 0:
            sys.stderr.write(res.stdout + "\n" + res.stderr + "\n")
            raise SystemExit(res.returncode)
        print(res.stdout.strip())
        assert "OPENSLES_BRIDGE=PASS|" in res.stdout

if __name__ == "__main__":
    main()
