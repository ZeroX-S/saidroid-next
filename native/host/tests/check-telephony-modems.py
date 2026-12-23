#!/usr/bin/env python3
"""Run the real HostApi JNI reader against scripted replies on a private D-Bus."""
import argparse
import itertools
import json
from pathlib import Path
import subprocess
import tempfile

# The filter runs on GIO's worker thread. Each scripted reply specifies its
# expected path and method, including queries to modems that do not win.
SERVER = r'''
#include <gio/gio.h>
#include <stdio.h>
#include <string.h>

static GDBusMessage *reply(GDBusConnection *bus, GDBusMessage *msg, gboolean incoming, gpointer unused) {
    if (!incoming || g_dbus_message_get_message_type(msg) != G_DBUS_MESSAGE_TYPE_METHOD_CALL)
        return msg;
    char line[8192];
    g_assert(fgets(line, sizeof(line), stdin));
    char **row = g_strsplit(g_strchomp(line), "\t", 4);
    g_assert_cmpstr(g_dbus_message_get_path(msg), ==, row[0]);
    g_assert_cmpstr(g_dbus_message_get_interface(msg), ==, row[1]);
    g_assert_cmpstr(g_dbus_message_get_member(msg), ==, row[2]);
    GDBusMessage *out;
    if (!strcmp(row[3], "error")) {
        out = g_dbus_message_new_method_error_literal(msg, "org.ofono.Error.Failed", "Unavailable");
    } else {
        GError *error = NULL;
        GVariant *body = g_variant_parse(NULL, row[3], NULL, NULL, &error);
        g_assert_no_error(error);
        out = g_dbus_message_new_method_reply(msg);
        g_dbus_message_set_body(out, body);
        g_variant_unref(body);
    }
    g_strfreev(row);
    g_assert(g_dbus_connection_send_message(bus, out, G_DBUS_SEND_MESSAGE_FLAGS_NONE, NULL, NULL));
    g_object_unref(out);
    g_object_unref(msg);
    return NULL;
}

int main(int argc, char **argv) {
    GError *error = NULL;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    g_assert_no_error(error);
    GVariant *result = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus",
        "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
        g_variant_new("(su)", "org.ofono", 0u), G_VARIANT_TYPE("(u)"),
        G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &error);
    g_assert_no_error(error);
    g_variant_unref(result);
    g_dbus_connection_add_filter(bus, reply, NULL, NULL);
    g_setenv("DBUS_SYSTEM_BUS_ADDRESS", g_getenv("DBUS_SESSION_BUS_ADDRESS"), TRUE);
    gint status;
    g_spawn_sync(NULL, argv+1, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, &status, &error);
    g_assert_no_error(error);
    g_assert(g_spawn_check_wait_status(status, NULL));
    g_assert(getchar() == EOF);
    return 0;
}
'''

PROBE = '''
public class ModemProbe {
    public static void main(String[] args) {
        for (int i = 0; i < Integer.parseInt(args[0]); i++)
            System.out.println(org.saildroid.host.HostApi.telephonySnapshot());
    }
}
'''


def cases():
    # Sorted object paths are stable even when two fully active candidates tie.
    for facts, winner in [
        (('data', 'empty'), 0), (('empty', 'data'), 1),
        (('registered', 'data', 'ready'), 1), (('ready', 'roaming'), 1),
        (('absent', 'ready'), 1), (('empty', 'absent'), 1),
        (('off', 'powered'), 1), (('data', 'data'), 0),
        (('failed', 'data'), 1), (('absent', 'failed'), 0),
    ]:
        for order in itertools.permutations(range(len(facts))):
            yield facts, winner, order


def script(facts, winner, order):
    paths = ['/radio_' + str(i) for i in range(len(facts))]
    rows = []
    for i in order:
        f = facts[i]
        interfaces = ['VoiceCallManager']
        if f not in ('empty', 'powered', 'off'):
            interfaces += ['SimManager', 'NetworkRegistration', 'ConnectionManager']
        names = ['org.ofono.' + name for name in interfaces]
        rows.append(f"(objectpath '{paths[i]}', {{'Interfaces':<{names}>, "
                    f"'Online':<{str(f not in ('powered', 'off')).lower()}>, "
                    f"'Powered':<{str(f != 'off').lower()}>, 'Serial':<'private'>}})")
    yield "/\torg.ofono.Manager\tGetModems\t([" + ','.join(rows) + "],)"
    for i, f in enumerate(facts):
        if f in ('empty', 'powered', 'off'):
            continue
        prefix = paths[i] + '\torg.ofono.'
        present = str(f != 'absent').lower()
        sim = ("({'Present':<" + present + ">, 'PinRequired':<'none'>, "
               "'SubscriberIdentity':<'private'>, 'CardIdentifier':<'private'>},)")
        yield prefix + 'SimManager\tGetProperties\t' + ('error' if f == 'failed' else sim)
        status = {'data': 'registered', 'registered': 'registered', 'roaming': 'roaming'}.get(f, 'searching')
        yield prefix + f"NetworkRegistration\tGetProperties\t({{'Status':<'{status}'>, 'Name':<'radio{i}'>}},)"
        yield prefix + "ConnectionManager\tGetProperties\t({'Powered':<false>},)"
        contexts = ["(objectpath '/other', {'Active':<true>, 'Type':<'ims'>})",
                    "(objectpath '/unknown', {'Active':<true>})",
                    "(objectpath '/data', {'Type':<'internet'>, 'Active':<" + str(f == 'data').lower() + ">})"]
        yield prefix + "ConnectionManager\tGetContexts\t([" + ','.join(contexts) + "],)"
    yield paths[winner] + "\torg.ofono.VoiceCallManager\tGetCalls\t([(objectpath '/c', {'State':<'active'>})],)"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--host-api', type=Path, required=True)
    parser.add_argument('--classes', type=Path, required=True)
    args = parser.parse_args()
    inputs = list(cases())
    replies = ''.join(line + '\n' for case in inputs for line in script(*case))
    with tempfile.TemporaryDirectory(prefix='sd-modems-') as work:
        root = Path(work)
        (root / 'lib').mkdir()
        (root / 'lib/libsdhostapi.so').symlink_to(args.host_api.resolve(strict=True))
        (root / 'ModemProbe.java').write_text(PROBE)
        (root / 'server.c').write_text(SERVER)
        flags = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'gio-2.0'], text=True).split()
        subprocess.run(['cc', '-o', root / 'server', root / 'server.c', *flags], check=True)
        subprocess.run(['javac', '-cp', args.classes, root / 'ModemProbe.java'], check=True)
        proc = subprocess.run(['dbus-run-session', '--', 'env', 'ANDROID_ROOT=' + work,
                               'G_DEBUG=fatal-criticals', root / 'server', 'java', '-cp',
                               f'{work}:{args.classes}', 'ModemProbe', str(len(inputs))],
                              text=True, input=replies, stdout=subprocess.PIPE, timeout=30, check=True)
    seen = {}
    for line, (facts, winner, _) in zip(proc.stdout.splitlines(), inputs, strict=True):
        assert 'private' not in line and '/radio_' not in line
        assert line == seen.setdefault(facts, line), facts
        state = json.loads(line)
        selected = facts[winner]
        assert state['modemCount'] == len(facts) and state['callState'] == 2
        assert state['dataConnected'] == state['dataEnabled'] == (selected == 'data')
        assert state['simReady'] == state['simPresent'] == (selected in ('data', 'ready', 'registered', 'roaming'))
        assert state['roaming'] == (selected == 'roaming')
        if selected != 'powered':
            assert state['operatorName'] == 'radio' + str(winner)
    print(f'MULTI_MODEM=PASS|sets={len(seen)}|permutations={len(inputs)}|snapshot=identical|private_bus=true')


if __name__ == '__main__':
    main()
