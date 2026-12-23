#!/usr/bin/env python3
"""Exercise the plugin worker, malformed CSD, buffer ownership and no-output deadline."""
import os
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
PLUGIN = r"""
#include <gst/gst.h>
#include <signal.h>
#include <unistd.h>
#define PACKAGE "codec-fixture"
typedef struct { GstElement parent; } Fixture;
typedef struct { GstElementClass parent; } FixtureClass;
G_DEFINE_TYPE(Fixture, fixture, GST_TYPE_ELEMENT)
static void fixture_init(Fixture *f) { BODY }
static void fixture_class_init(FixtureClass *klass) {
    gst_element_class_set_static_metadata(GST_ELEMENT_CLASS(klass),
        "Probe fixture", "Codec/Decoder/Video/Hardware", "Probe fixture", "Test");
}
static gboolean register_plugin(GstPlugin *plugin) {
    return gst_element_register(plugin, "NAMEdec", GST_RANK_PRIMARY, fixture_get_type());
}
GST_PLUGIN_DEFINE(GST_VERSION_MAJOR, GST_VERSION_MINOR, NAME, "Test",
                  register_plugin, "1.0", "LGPL", PACKAGE, "local")
"""


def main():
    java = Path(os.environ['JAVA_HOME']) / 'include'
    flags = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'gstreamer-1.0',
                                     'gstreamer-app-1.0', 'gstreamer-video-1.0'], text=True).split()
    with tempfile.TemporaryDirectory(prefix='codec-probes-') as temp:
        work = Path(temp)
        for name, body in [('sdfault', 'raise(SIGSEGV);'), ('sdhang', 'for (;;) pause();')]:
            src = work / (name + '.c')
            src.write_text(PLUGIN.replace('Fixture', name.title() + 'Fixture').replace('NAME', name).replace('BODY', body))
            subprocess.run(['gcc', '-fPIC', '-shared', src, '-o', work / ('libgst' + name + '.so'),
                            *flags], check=True)
        exe = work / 'probe'
        subprocess.run(['g++', '-std=c++17', '-O2', '-I', java, '-I', java / 'linux',
                        HERE / 'codec-reliability.cpp', '-Wl,--wrap=gst_buffer_map',
                        '-o', exe, *flags, '-pthread', '-ldl'], check=True)
        plugins = os.getenv('GST_PLUGIN_PATH_1_0') or os.getenv('GST_PLUGIN_PATH', '')
        env = dict(os.environ, GST_PLUGIN_PATH_1_0=(temp + ':' + plugins).rstrip(':'),
                   GST_REGISTRY_1_0=str(work / 'registry'), EXIT_MARKER=str(work / 'exit'))
        result = subprocess.run([exe], env=env, capture_output=True, text=True, timeout=25)
        print(result.stderr, end='')
        result.check_returncode()
        assert not (work / 'exit').exists()
        for name, reason in [('sdfaultdec', 'signal'), ('sdhangdec', 'timeout')]:
            assert any('SDCODEC=plugin_probe_failed|factory=' + name in line and
                       '|reason=' + reason in line for line in result.stderr.splitlines())
        assert 'SDCODEC=pipeline_parse_failed|' in result.stderr
        assert 'debug=decode stage not-negotiated' in result.stderr and 'DEADBEEF' not in result.stderr
        assert result.stderr.count('SDCODEC=first_output_timeout|') == 1
        assert '|samples=0|rejected=0|ready=0|rendered=0|bus_errors=0|action=recoverable' in result.stderr
        print('CODEC_RELIABILITY=PASS|segtrap=off|crash=contained|timeout=contained|map=balanced|hevc=ok|watchdog=ok')


if __name__ == '__main__':
    main()
