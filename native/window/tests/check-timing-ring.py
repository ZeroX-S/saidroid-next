#!/usr/bin/env python3
"""Verify lock-free SdFrameTiming MPSC ring buffer, zero-alloc disabled path, overflow accounting, and JSONL analyzer."""
from pathlib import Path
import json
import subprocess
import sys
import tempfile

REPO = Path(__file__).resolve().parents[3]

HARNESS = r'''
#define _GNU_SOURCE
#include "sdtiming.h"

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static _Atomic uint64_t g_ok_count = 0;
static _Atomic uint64_t g_drop_count = 0;

struct worker_arg {
    int id;
    int iterations;
};

static void *producer_thread(void *arg) {
    struct worker_arg *w = (struct worker_arg *)arg;
    for (int i = 0; i < w->iterations; ++i) {
        sd_timing_stage_t st = (sd_timing_stage_t)(i % SD_TIMING_STAGE_COUNT);
        int ok = sd_timing_record(st, 0, (uint64_t)(w->id * 100000 + i + 1), 0, w->id, i);
        if (ok) atomic_fetch_add_explicit(&g_ok_count, 1, memory_order_relaxed);
        else atomic_fetch_add_explicit(&g_drop_count, 1, memory_order_relaxed);
    }
    return NULL;
}

int main(int argc, char **argv) {
    assert(argc == 3);
    const char *stress_path = argv[1];
    const char *pipeline_path = argv[2];

    unsetenv("SAILDROID_FRAME_TIMING");
    unsetenv("SAILDROID_GPU_TIMING");

    /* 1. Disabled by default: zero allocation, returns 0 without blocking. */
    assert(sd_timing_is_enabled() == 0);
    assert(sd_timing_record(SD_TIMING_T1_VSYNC_GRANT, 1000, 1, 0, 0, 0) == 0);
    sd_timing_stats_t st;
    sd_timing_get_stats(&st);
    assert(st.enabled == 0);
    assert(st.ring_allocated == 0);
    assert(st.recorded == 0);
    assert(st.dropped == 0);

    /* 2. Multi-producer concurrency + overflow stress test. */
    sd_timing_configure("com.example.stress", stress_path);
    assert(sd_timing_set_enabled(1) == 0);
    assert(sd_timing_is_enabled() == 1);

    enum { NTHREADS = 4, ITERS = 6000 };
    pthread_t tids[NTHREADS];
    struct worker_arg args[NTHREADS];
    for (int i = 0; i < NTHREADS; ++i) {
        args[i].id = i + 1;
        args[i].iterations = ITERS;
        assert(pthread_create(&tids[i], NULL, producer_thread, &args[i]) == 0);
    }
    for (int i = 0; i < NTHREADS; ++i) {
        assert(pthread_join(tids[i], NULL) == 0);
    }
    assert(sd_timing_dump() == 0);
    sd_timing_get_stats(&st);
    uint64_t total_attempts = (uint64_t)NTHREADS * (uint64_t)ITERS;
    uint64_t ok_n = atomic_load(&g_ok_count);
    uint64_t drop_n = atomic_load(&g_drop_count);
    assert(ok_n + drop_n == total_attempts);
    assert(st.ring_allocated == 1);
    assert(st.recorded == ok_n);
    assert(st.dropped == drop_n);
    assert(st.written == st.recorded);
    assert(st.recorded > 0);
    sd_timing_shutdown();

    /* 3. Clean 7-stage synthetic pipeline trace (including 2 slow frames) for analyzer verification. */
    sd_timing_configure("com.example.qq", pipeline_path);
    assert(sd_timing_set_enabled(1) == 0);
    int64_t base_ns = 1000000000000LL;
    for (int f = 1; f <= 20; ++f) {
        uint64_t fid = sd_timing_next_frame_id();
        int64_t t1 = base_ns + (int64_t)f * 16666667LL;
        int64_t t0 = t1 - 2000000LL; /* 2 ms before vsync */
        int64_t queue_ns = (f == 10 || f == 15) ? 45000000LL : 1500000LL; /* 45ms slow vs 1.5ms normal */
        int64_t draw_ns  = (f == 10 || f == 15) ? 12000000LL : 3500000LL;
        int64_t swap_ns  = 2500000LL;
        int64_t t2 = t1 + queue_ns;
        int64_t t3 = t2 + draw_ns;
        int64_t t4 = t3 + 500000LL;
        int64_t t5 = t4 + swap_ns;
        int64_t t6 = t5 + 400000LL;
        assert(sd_timing_record(SD_TIMING_T0_INPUT_RECV,  t0, fid, 0, 0, 0) == 1);
        assert(sd_timing_record(SD_TIMING_T1_VSYNC_GRANT, t1, fid, SD_TIMING_FLAG_GPU, 0, 0) == 1);
        assert(sd_timing_record(SD_TIMING_T2_UI_DISPATCH, t2, fid, 0, f, 0) == 1);
        assert(sd_timing_record(SD_TIMING_T3_DRAW_END,    t3, fid, 0, f, 0) == 1);
        assert(sd_timing_record(SD_TIMING_T4_SWAP_BEGIN,  t4, fid, SD_TIMING_FLAG_GPU, 1, f) == 1);
        assert(sd_timing_record(SD_TIMING_T5_SWAP_END,    t5, fid, SD_TIMING_FLAG_GPU, 1, f) == 1);
        assert(sd_timing_record(SD_TIMING_T6_WL_COMMIT,   t6, fid, SD_TIMING_FLAG_GPU, 1, 0) == 1);
    }
    assert(sd_timing_set_enabled(0) == 0);
    sd_timing_get_stats(&st);
    assert(st.enabled == 0);
    assert(st.recorded == 140);
    assert(st.written == 140);
    assert(st.dropped == 0);
    sd_timing_shutdown();

    printf("TIMING_RING_C=PASS|stress_recorded=%llu|stress_dropped=%llu|pipeline_written=%llu\n",
           (unsigned long long)ok_n, (unsigned long long)drop_n, (unsigned long long)st.written);
    return 0;
}
'''


def main() -> None:
    with tempfile.TemporaryDirectory(prefix='sd-timing-ring-') as tmp:
        tmp_dir = Path(tmp)
        harness_c = tmp_dir / 'harness.c'
        harness_c.write_text(HARNESS, encoding='utf-8')
        binary = tmp_dir / 'timing-ring-test'
        subprocess.run([
            'gcc', '-O2', '-Wall', '-Wextra', '-Werror', '-pthread',
            f'-I{REPO / "native/window"}',
            str(REPO / 'native/window/sdtiming.c'),
            str(harness_c),
            '-o', str(binary),
        ], check=True)
        stress_jsonl = tmp_dir / 'stress.jsonl'
        pipeline_jsonl = tmp_dir / 'pipeline.jsonl'
        out = subprocess.check_output([str(binary), str(stress_jsonl), str(pipeline_jsonl)], text=True)
        assert 'TIMING_RING_C=PASS' in out, out
        print(out.strip())

        # Verify offline analyzer on the synthetic 7-stage trace.
        rep_raw = subprocess.check_output([
            sys.executable, str(REPO / 'scripts/perf/analyze-frame-timing.py'),
            str(pipeline_jsonl), '--slow-ms', '30.0', '--json',
        ], text=True)
        rep = json.loads(rep_raw)
        assert rep['total_events'] == 140, rep
        assert rep['frames_tracked'] == 20, rep
        assert rep['dropped'] == 0, rep
        assert len(rep['slow_frames']) == 2, rep
        assert rep['stages']['T1->T2 (vsync_to_ui_dispatch)']['count'] == 20, rep
        assert abs(rep['stages']['T1->T2 (vsync_to_ui_dispatch)']['p50_ms'] - 1.5) < 0.05, rep
        assert abs(rep['stages']['T1->T2 (vsync_to_ui_dispatch)']['max_ms'] - 45.0) < 0.05, rep
        assert abs(rep['stages']['T4->T5 (egl_swap_buffers)']['p50_ms'] - 2.5) < 0.05, rep
        assert abs(rep['stages']['T0->T1 (input_to_vsync)']['p50_ms'] - 2.0) < 0.05, rep
        print(
            f"TIMING_ANALYZER=PASS|frames={rep['frames_tracked']}|slow={len(rep['slow_frames'])}"
            f"|queue_p50={rep['stages']['T1->T2 (vsync_to_ui_dispatch)']['p50_ms']}ms"
            f"|queue_max={rep['stages']['T1->T2 (vsync_to_ui_dispatch)']['max_ms']}ms"
        )


if __name__ == '__main__':
    main()
