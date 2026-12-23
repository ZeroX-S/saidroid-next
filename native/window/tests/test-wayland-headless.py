#!/usr/bin/env python3
"""Headless Wayland compositor + libsdwindow.so JNI direct-SHM, Cover SHM, and S15 wl_data_device clipboard tests."""
from pathlib import Path
import argparse
import os
import re
import select
import shutil
import subprocess
import tempfile
import time


REPO = Path(__file__).resolve().parents[3]

VM_RUNTIME_JAVA = r'''
package dalvik.system;
public class VMRuntime {
    private static final VMRuntime runtime = new VMRuntime();
    public static VMRuntime getRuntime() { return runtime; }
    public boolean is64Bit() { return true; }
    public Object newUnpaddedArray(Class<?> type, int count) {
        return java.lang.reflect.Array.newInstance(type, count);
    }
}
'''

CLOSE_GUARD_JAVA = r'''
package dalvik.system;
public final class CloseGuard {
    private static final CloseGuard NOOP = new CloseGuard();
    public static CloseGuard get() { return NOOP; }
    public void open(String closer) {}
    public void close() {}
    public void warnIfOpen() {}
}
'''

BINDER_SHIM_JAVA = r'''
package android.os;
import java.io.FileDescriptor;
public class Binder implements IBinder {
    private IInterface owner;
    private String descriptor;
    public Binder() {}
    public static int getCallingUid() { return 10000; }
    public static int getCallingPid() { return 1234; }
    public void attachInterface(IInterface owner, String descriptor) {
        this.owner = owner;
        this.descriptor = descriptor;
    }
    public String getInterfaceDescriptor() { return descriptor; }
    public IInterface queryLocalInterface(String d) {
        return this.descriptor != null && this.descriptor.equals(d) ? owner : null;
    }
    public boolean pingBinder() { return true; }
    public boolean isBinderAlive() { return true; }
    public void dump(FileDescriptor fd, String[] args) {}
    public void dumpAsync(FileDescriptor fd, String[] args) {}
    public void shellCommand(FileDescriptor in, FileDescriptor out, FileDescriptor err,
                             String[] args, ShellCallback cb, ResultReceiver rr) {}
    public boolean transact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
        return onTransact(code, data, reply, flags);
    }
    protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
        return false;
    }
    public void linkToDeath(DeathRecipient recipient, int flags) throws RemoteException {}
    public boolean unlinkToDeath(DeathRecipient recipient, int flags) { return true; }
}
'''

PROCESS_SHIM_JAVA = r'''
package android.os;
public class Process {
    public static int myUid() { return 10000; }
    public static int myPid() { return 1234; }
}
'''

HANDLER_SHIM_JAVA = r'''
package android.os;
public class Handler {
    public Handler() {}
    public Handler(Looper looper) {}
    public boolean sendMessage(Message msg) { return true; }
    public boolean post(Runnable r) { if (r != null) r.run(); return true; }
    public boolean postDelayed(Runnable r, long delay) { return true; }
    public void removeCallbacks(Runnable r) {}
}
'''

MESSAGE_SHIM_JAVA = r'''
package android.os;
public final class Message {
    public static Message obtain(Handler h, Runnable r) { return new Message(); }
    public void setAsynchronous(boolean async) {}
}
'''

BUILD_SHIM_JAVA = r'''
package android.os;
public class Build {
    public static class VERSION {
        public static final int SDK_INT = 28;
    }
}
'''

EGL14_SHIM_JAVA = r'''
package android.opengl;
public class EGL14 {
    private static native EGLSurface _eglCreateWindowSurface(EGLDisplay d, EGLConfig c, Object w, int[] a, int o);
    private static native EGLSurface _eglCreateWindowSurfaceTexture(EGLDisplay d, EGLConfig c, Object w, int[] a, int o);
}
'''

PROBE_JAVA = r'''
import android.content.ClipData;
import android.content.IClipboard;
import android.content.IOnPrimaryClipChangedListener;
import android.os.Handler;
import android.os.MessageQueue;
import android.view.DisplayEventReceiver;
import android.view.Surface;
import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.lang.ref.WeakReference;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.util.HashSet;
import java.util.Set;
import java.util.concurrent.atomic.AtomicInteger;

public final class WaylandHeadlessProbe {
    static void require(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    static String makePattern(String tag, int targetBytes) {
        StringBuilder sb = new StringBuilder(targetBytes + 64);
        int idx = 0;
        while (sb.length() < targetBytes) {
            sb.append('[').append(tag).append(':').append(idx++).append(":0123456789abcdef]");
        }
        return sb.substring(0, targetBytes);
    }

    public static void main(String[] args) throws Throwable {
        System.load(args[0]);
        String mode = args.length > 1 ? args[1] : "weston";

        Field mainField = SdWindowHost.class.getDeclaredField("main");
        mainField.setAccessible(true);
        mainField.set(null, new Handler());

        Method nativeInstall = SdWindowHost.class.getDeclaredMethod("nativeInstall");
        nativeInstall.setAccessible(true);
        nativeInstall.invoke(null);

        if ("clipboard".equals(mode)) {
            runClipboardInteractive();
            return;
        }

        // Verify DisplayEventReceiver & Surface JNI registrations dispatch through cached jmethodIDs.
        Method dispInit = DisplayEventReceiver.class.getDeclaredMethod(
            "nativeInit", WeakReference.class, MessageQueue.class, int.class);
        Method dispSchedule = DisplayEventReceiver.class.getDeclaredMethod("nativeScheduleVsync", long.class);
        Method dispDispose = DisplayEventReceiver.class.getDeclaredMethod("nativeDispose", long.class);
        dispInit.setAccessible(true);
        dispSchedule.setAccessible(true);
        dispDispose.setAccessible(true);

        Method surfValid = Surface.class.getDeclaredMethod("nativeIsValid", long.class);
        Method surfBehind = Surface.class.getDeclaredMethod("nativeIsConsumerRunningBehind", long.class);
        Method surfWidth = Surface.class.getDeclaredMethod("nativeGetWidth", long.class);
        Method surfHeight = Surface.class.getDeclaredMethod("nativeGetHeight", long.class);
        surfValid.setAccessible(true);
        surfBehind.setAccessible(true);
        surfWidth.setAccessible(true);
        surfHeight.setAccessible(true);

        require(!((Boolean) surfValid.invoke(null, 999999L)), "Unallocated surface id should not be valid");
        for (Method m : new Method[]{surfBehind, surfWidth, surfHeight}) {
            try {
                m.invoke(null, 999999L);
                throw new AssertionError("Expected IllegalArgumentException from " + m.getName());
            } catch (java.lang.reflect.InvocationTargetException expected) {
                require(expected.getCause() instanceof IllegalArgumentException,
                        "Unexpected exception from " + m.getName() + ": " + expected.getCause());
            }
        }

        Method nativeStart = SdWindowHost.class.getDeclaredMethod(
            "nativeStart", String.class, String.class, int.class, int.class);
        Method nativeDirectAcquire = SdWindowHost.class.getDeclaredMethod("nativeDirectAcquire");
        Method nativeDirectCommit = SdWindowHost.class.getDeclaredMethod("nativeDirectCommit");
        Method nativeRequestFrame = SdWindowHost.class.getDeclaredMethod("nativeRequestFrame");
        Method nativeSelectHardware = SdWindowHost.class.getDeclaredMethod("nativeSelectHardware", boolean.class);
        Method nativeCoverFrame = SdWindowHost.class.getDeclaredMethod("nativeCoverFrame", int[].class, int.class, int.class);
        Method nativeCoverCancel = SdWindowHost.class.getDeclaredMethod("nativeCoverCancel");
        Method nativeCoverLifecycleComplete = SdWindowHost.class.getDeclaredMethod("nativeCoverLifecycleComplete", long.class);
        Method nativeStop = SdWindowHost.class.getDeclaredMethod("nativeStop");
        Method nativeClientHeight = SdWindowHost.class.getDeclaredMethod("nativeClientHeight");
        nativeStart.setAccessible(true);
        nativeDirectAcquire.setAccessible(true);
        nativeDirectCommit.setAccessible(true);
        nativeRequestFrame.setAccessible(true);
        nativeSelectHardware.setAccessible(true);
        nativeCoverFrame.setAccessible(true);
        nativeCoverCancel.setAccessible(true);
        nativeCoverLifecycleComplete.setAccessible(true);
        nativeStop.setAccessible(true);
        nativeClientHeight.setAccessible(true);

        int w = 320, h = 480;
        boolean started = (Boolean) nativeStart.invoke(null, "HeadlessProbe", "org.saildroid.probe", w, h);
        require(started, "SdWindowHost.nativeStart failed against headless Weston");
        require(((Integer) nativeClientHeight.invoke(null)) > 0, "nativeClientHeight must be positive");

        // Drive 12 direct-SHM frames and assert DirectByteBuffer GlobalRef caching (<= 3 distinct objects).
        Set<Integer> bufferIdentities = new HashSet<Integer>();
        int committed = 0;
        for (int frame = 0; frame < 15 && committed < 10; frame++) {
            ByteBuffer direct = null;
            for (int spin = 0; spin < 40 && direct == null; spin++) {
                direct = (ByteBuffer) nativeDirectAcquire.invoke(null);
                if (direct == null) Thread.sleep(10L);
            }
            if (direct == null) continue;
            require(direct.isDirect(), "Acquired SHM buffer must be a DirectByteBuffer");
            require(direct.capacity() >= w * h * 4, "Unexpected SHM capacity: " + direct.capacity());
            bufferIdentities.add(System.identityHashCode(direct));

            direct.clear();
            direct.putInt(0, 0xFF112233 + frame);
            boolean ok = (Boolean) nativeDirectCommit.invoke(null);
            require(ok, "nativeDirectCommit returned false");
            nativeRequestFrame.invoke(null);
            committed++;
            Thread.sleep(16L);
        }
        require(committed >= 6, "Too few frames committed to headless Weston: " + committed);
        require(bufferIdentities.size() >= 1 && bufferIdentities.size() <= 3,
                "DirectByteBuffer GlobalRefs were not cached per triple-buffer slot: count=" + bufferIdentities.size());

        // Exercise HWUI Cover SHM ping-pong commits (2x upscale 160x240 -> 320x480) and guard checks.
        nativeSelectHardware.invoke(null, true);
        try {
            nativeCoverFrame.invoke(null, null, 160, 240);
            throw new AssertionError("Expected IllegalArgumentException for null cover pixels");
        } catch (java.lang.reflect.InvocationTargetException expected) {
            require(expected.getCause() instanceof IllegalArgumentException,
                    "Unexpected exception for null cover frame: " + expected.getCause());
        }
        int cw = w / 2, ch = h / 2;
        int[] coverPixels = new int[cw * ch];
        for (int cycle = 0; cycle < 3; cycle++) {
            int color = cycle == 0 ? 0xFFFF0000 : (cycle == 1 ? 0xFF00FF00 : 0xFF0000FF);
            java.util.Arrays.fill(coverPixels, color);
            long generation = (Long)nativeCoverFrame.invoke(null, coverPixels, cw, ch);
            if (generation < 0) throw new AssertionError("Cover frame was not queued");
            Thread.sleep(35L);
            nativeCoverLifecycleComplete.invoke(null, generation);
        }
        nativeCoverCancel.invoke(null);
        nativeRequestFrame.invoke(null);
        Thread.sleep(70L);
        nativeSelectHardware.invoke(null, false);
        Thread.sleep(45L);

        nativeStop.invoke(null);
        Thread.sleep(80L);
        System.out.println("WAYLAND_WESTON_SUBTEST=PASS|committed=" + committed + "|cached_buffers=" + bufferIdentities.size() + "|cover_cycles=3");
    }

    private static void runClipboardInteractive() throws Throwable {
        final String pkg = SdApkPackage.NAME;
        Method nativeStart = SdWindowHost.class.getDeclaredMethod(
            "nativeStart", String.class, String.class, int.class, int.class);
        Method nativeStop = SdWindowHost.class.getDeclaredMethod("nativeStop");
        nativeStart.setAccessible(true);
        nativeStop.setAccessible(true);

        Field startedField = SdWindowHost.class.getDeclaredField("started");
        startedField.setAccessible(true);

        boolean started = (Boolean) nativeStart.invoke(null, "ClipProbe", "org.saildroid.clipprobe", 320, 480);
        require(started, "nativeStart failed against Wayland clipboard compositor");
        startedField.setBoolean(null, true);

        IClipboard clip = IClipboard.Stub.asInterface(SdClipboard.binder());
        final AtomicInteger changes = new AtomicInteger();
        clip.addPrimaryClipChangedListener(new IOnPrimaryClipChangedListener.Stub() {
            @Override public void dispatchPrimaryClipChanged() {
                changes.incrementAndGet();
            }
        }, pkg);

        System.out.println("READY");
        System.out.flush();

        BufferedReader reader = new BufferedReader(new InputStreamReader(System.in, StandardCharsets.UTF_8));
        String line;
        while ((line = reader.readLine()) != null) {
            if ("STOP".equals(line)) {
                startedField.setBoolean(null, false);
                nativeStop.invoke(null);
                Thread.sleep(60L);
                System.out.println("STOPPED");
                System.out.flush();
                return;
            }
            if (line.startsWith("SET_PLAIN ")) {
                String text = line.substring("SET_PLAIN ".length());
                clip.setPrimaryClip(ClipData.newPlainText("p", text), pkg);
                System.out.println("OK changes=" + changes.get());
                System.out.flush();
            } else if (line.startsWith("SET_HTML ")) {
                int sep = line.indexOf('|');
                String plain = line.substring("SET_HTML ".length(), sep);
                String html = line.substring(sep + 1);
                clip.setPrimaryClip(ClipData.newHtmlText("h", plain, html), pkg);
                System.out.println("OK changes=" + changes.get());
                System.out.flush();
            } else if (line.startsWith("SET_LARGE ")) {
                String[] parts = line.split(" ");
                String tag = parts[1];
                int size = Integer.parseInt(parts[2]);
                clip.setPrimaryClip(ClipData.newPlainText("large", makePattern(tag, size)), pkg);
                System.out.println("OK changes=" + changes.get());
                System.out.flush();
            } else if ("CLEAR".equals(line)) {
                clip.clearPrimaryClip(pkg);
                System.out.println("OK changes=" + changes.get());
                System.out.flush();
            } else if (line.startsWith("WAIT_TEXT ")) {
                String expected = line.substring("WAIT_TEXT ".length());
                long deadline = System.nanoTime() + 2500000000L;
                String got = null;
                String gotHtml = null;
                while (System.nanoTime() < deadline) {
                    ClipData cur = clip.getPrimaryClip(pkg);
                    if (cur != null && cur.getItemCount() > 0 && cur.getItemAt(0).getText() != null) {
                        got = cur.getItemAt(0).getText().toString();
                        gotHtml = cur.getItemAt(0).getHtmlText();
                        if (expected.equals(got)) break;
                    }
                    Thread.sleep(10L);
                }
                require(expected.equals(got), "Expected text '" + expected + "', got '" + got + "'");
                System.out.println("MATCH changes=" + changes.get() + "|html=" + (gotHtml == null ? "" : gotHtml));
                System.out.flush();
            } else if (line.startsWith("WAIT_LARGE ")) {
                String[] parts = line.split(" ");
                String expected = makePattern(parts[1], Integer.parseInt(parts[2]));
                long deadline = System.nanoTime() + 2500000000L;
                boolean matched = false;
                int actualLen = -1;
                while (System.nanoTime() < deadline) {
                    ClipData cur = clip.getPrimaryClip(pkg);
                    if (cur != null && cur.getItemCount() > 0 && cur.getItemAt(0).getText() != null) {
                        String s = cur.getItemAt(0).getText().toString();
                        actualLen = s.length();
                        if (expected.equals(s)) {
                            matched = true;
                            break;
                        }
                    }
                    Thread.sleep(10L);
                }
                require(matched, "900 KiB host->Java payload mismatch, actualLen=" + actualLen);
                System.out.println("MATCH_LARGE changes=" + changes.get());
                System.out.flush();
            } else if ("CHANGES".equals(line)) {
                System.out.println("CHANGES=" + changes.get());
                System.out.flush();
            }
        }
    }
}
'''

WL_CLIP_COMPOSITOR_C = r'''
#define _GNU_SOURCE
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include "xdg-shell-server-protocol.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct client_surface {
    struct wl_resource *surface_res;
    struct wl_resource *xdg_surface_res;
    struct wl_resource *toplevel_res;
    struct wl_resource *attached_buffer;
    struct wl_resource *frame_cb;
    char app_id[128];
    int configured_sent;
    struct client_surface *next;
};

struct seat_client {
    struct wl_client *client;
    struct wl_resource *keyboard_res;
    struct wl_resource *data_device_res;
    struct seat_client *next;
};

struct server_source {
    struct wl_resource *res;
    char mimes[16][128];
    int mime_count;
};

struct server_offer {
    struct server_source *source;
};

static struct wl_display *srv_display;
static struct client_surface *surfaces;
static struct seat_client *seat_clients;
static struct server_source *active_selection;
static struct client_surface *focused_surface;
static uint32_t next_serial = 10;
static int offer_receive_count = 0;

static struct seat_client *get_seat_client(struct wl_client *c, int create) {
    for (struct seat_client *sc = seat_clients; sc; sc = sc->next) {
        if (sc->client == c) return sc;
    }
    if (!create) return NULL;
    struct seat_client *sc = calloc(1, sizeof(*sc));
    sc->client = c;
    sc->next = seat_clients;
    seat_clients = sc;
    return sc;
}

static void offer_accept(struct wl_client *c, struct wl_resource *r, uint32_t serial, const char *mime) {
    (void)c; (void)r; (void)serial; (void)mime;
}
static void offer_receive(struct wl_client *c, struct wl_resource *r, const char *mime, int32_t fd) {
    (void)c;
    struct server_offer *so = wl_resource_get_user_data(r);
    offer_receive_count++;
    if (so && so->source && so->source->res) {
        wl_data_source_send_send(so->source->res, mime, fd);
    }
    close(fd);
}
static void offer_destroy_req(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}
static void offer_finish(struct wl_client *c, struct wl_resource *r) { (void)c; (void)r; }
static void offer_set_actions(struct wl_client *c, struct wl_resource *r, uint32_t a, uint32_t p) {
    (void)c; (void)r; (void)a; (void)p;
}
static const struct wl_data_offer_interface offer_impl = {
    offer_accept, offer_receive, offer_destroy_req, offer_finish, offer_set_actions
};
static void offer_res_destroy(struct wl_resource *r) {
    free(wl_resource_get_user_data(r));
}

static void send_selection_to_client(struct wl_client *c) {
    struct seat_client *sc = get_seat_client(c, 0);
    if (!sc || !sc->data_device_res) return;
    if (!active_selection || !active_selection->res) {
        wl_data_device_send_selection(sc->data_device_res, NULL);
        return;
    }
    struct server_offer *so = calloc(1, sizeof(*so));
    so->source = active_selection;
    struct wl_resource *offer_res = wl_resource_create(
        c, &wl_data_offer_interface, wl_resource_get_version(sc->data_device_res), 0);
    wl_resource_set_implementation(offer_res, &offer_impl, so, offer_res_destroy);
    wl_data_device_send_data_offer(sc->data_device_res, offer_res);
    for (int i = 0; i < active_selection->mime_count; i++) {
        wl_data_offer_send_offer(offer_res, active_selection->mimes[i]);
    }
    wl_data_device_send_selection(sc->data_device_res, offer_res);
}

static void src_offer(struct wl_client *c, struct wl_resource *r, const char *mime) {
    (void)c;
    struct server_source *ss = wl_resource_get_user_data(r);
    if (ss && ss->mime_count < 16 && mime) {
        snprintf(ss->mimes[ss->mime_count++], 128, "%s", mime);
    }
}
static void src_destroy_req(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}
static void src_set_actions(struct wl_client *c, struct wl_resource *r, uint32_t a) { (void)c; (void)r; (void)a; }
static const struct wl_data_source_interface src_impl = { src_offer, src_destroy_req, src_set_actions };

static void src_res_destroy(struct wl_resource *r) {
    struct server_source *ss = wl_resource_get_user_data(r);
    if (active_selection == ss) active_selection = NULL;
    for (uint32_t i = 0; ; i++) {
        break;
    }
    if (ss) ss->res = NULL;
    free(ss);
}

static void dd_start_drag(struct wl_client *c, struct wl_resource *r, struct wl_resource *src,
                          struct wl_resource *orig, struct wl_resource *icon, uint32_t ser) {
    (void)c; (void)r; (void)src; (void)orig; (void)icon; (void)ser;
}
static void dd_set_selection(struct wl_client *c, struct wl_resource *r, struct wl_resource *src_res, uint32_t ser) {
    (void)r; (void)ser;
    struct server_source *new_src = src_res ? wl_resource_get_user_data(src_res) : NULL;
    if (active_selection && active_selection != new_src && active_selection->res) {
        wl_data_source_send_cancelled(active_selection->res);
    }
    active_selection = new_src;
    if (focused_surface && wl_resource_get_client(focused_surface->surface_res) == c) {
        send_selection_to_client(c);
    } else if (focused_surface) {
        send_selection_to_client(wl_resource_get_client(focused_surface->surface_res));
    }
}
static void dd_release(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static const struct wl_data_device_interface dd_impl = { dd_start_drag, dd_set_selection, dd_release };
static void dd_res_destroy(struct wl_resource *r) {
    struct seat_client *sc = wl_resource_get_user_data(r);
    if (sc && sc->data_device_res == r) sc->data_device_res = NULL;
}

static void ddm_create_data_source(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct server_source *ss = calloc(1, sizeof(*ss));
    ss->res = wl_resource_create(c, &wl_data_source_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(ss->res, &src_impl, ss, src_res_destroy);
}
static void ddm_get_data_device(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *seat_res) {
    (void)seat_res;
    struct seat_client *sc = get_seat_client(c, 1);
    struct wl_resource *dd = wl_resource_create(c, &wl_data_device_interface, wl_resource_get_version(r), id);
    sc->data_device_res = dd;
    wl_resource_set_implementation(dd, &dd_impl, sc, dd_res_destroy);
}
static const struct wl_data_device_manager_interface ddm_impl = { ddm_create_data_source, ddm_get_data_device };
static void bind_ddm(struct wl_client *c, void *d, uint32_t ver, uint32_t id) {
    (void)d;
    struct wl_resource *r = wl_resource_create(c, &wl_data_device_manager_interface, ver < 3 ? ver : 3, id);
    wl_resource_set_implementation(r, &ddm_impl, NULL, NULL);
}

static void kb_release(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static const struct wl_keyboard_interface kb_impl = { kb_release };
static void kb_res_destroy(struct wl_resource *r) {
    struct seat_client *sc = wl_resource_get_user_data(r);
    if (sc && sc->keyboard_res == r) sc->keyboard_res = NULL;
}

static void seat_get_pointer(struct wl_client *c, struct wl_resource *r, uint32_t id) { (void)c; (void)r; (void)id; }
static void seat_get_keyboard(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct seat_client *sc = get_seat_client(c, 1);
    struct wl_resource *kb = wl_resource_create(c, &wl_keyboard_interface, wl_resource_get_version(r), id);
    sc->keyboard_res = kb;
    wl_resource_set_implementation(kb, &kb_impl, sc, kb_res_destroy);
}
static void seat_get_touch(struct wl_client *c, struct wl_resource *r, uint32_t id) { (void)c; (void)r; (void)id; }
static void seat_release(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static const struct wl_seat_interface seat_impl = { seat_get_pointer, seat_get_keyboard, seat_get_touch, seat_release };
static void bind_seat(struct wl_client *c, void *d, uint32_t ver, uint32_t id) {
    (void)d;
    uint32_t v = ver < 3 ? ver : 3;
    struct wl_resource *r = wl_resource_create(c, &wl_seat_interface, v, id);
    wl_resource_set_implementation(r, &seat_impl, NULL, NULL);
    wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_KEYBOARD);
    if (v >= 2) wl_seat_send_name(r, "default");
}

static void region_destroy_req(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void region_op(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)c; (void)r; (void)x; (void)y; (void)w; (void)h;
}
static const struct wl_region_interface region_impl = { region_destroy_req, region_op, region_op };

static void surf_destroy_req(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void surf_attach(struct wl_client *c, struct wl_resource *r, struct wl_resource *buf, int32_t x, int32_t y) {
    (void)c; (void)x; (void)y;
    struct client_surface *cs = wl_resource_get_user_data(r);
    if (cs->attached_buffer && cs->attached_buffer != buf) {
        wl_buffer_send_release(cs->attached_buffer);
    }
    cs->attached_buffer = buf;
}
static void surf_damage(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)c; (void)r; (void)x; (void)y; (void)w; (void)h;
}
static void surf_frame(struct wl_client *c, struct wl_resource *r, uint32_t cb_id) {
    struct client_surface *cs = wl_resource_get_user_data(r);
    cs->frame_cb = wl_resource_create(c, &wl_callback_interface, 1, cb_id);
}
static void surf_set_region(struct wl_client *c, struct wl_resource *r, struct wl_resource *reg) {
    (void)c; (void)r; (void)reg;
}
static void surf_commit(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    struct client_surface *cs = wl_resource_get_user_data(r);
    if (cs->toplevel_res && cs->xdg_surface_res && !cs->configured_sent) {
        cs->configured_sent = 1;
        struct wl_array states;
        wl_array_init(&states);
        xdg_toplevel_send_configure(cs->toplevel_res, 320, 480, &states);
        wl_array_release(&states);
        xdg_surface_send_configure(cs->xdg_surface_res, ++next_serial);
    }
    if (cs->frame_cb) {
        wl_callback_send_done(cs->frame_cb, 16);
        wl_resource_destroy(cs->frame_cb);
        cs->frame_cb = NULL;
    }
}
static void surf_set_transform(struct wl_client *c, struct wl_resource *r, int32_t t) { (void)c; (void)r; (void)t; }
static void surf_set_scale(struct wl_client *c, struct wl_resource *r, int32_t s) { (void)c; (void)r; (void)s; }
static const struct wl_surface_interface surf_impl = {
    .destroy = surf_destroy_req,
    .attach = surf_attach,
    .damage = surf_damage,
    .frame = surf_frame,
    .set_opaque_region = surf_set_region,
    .set_input_region = surf_set_region,
    .commit = surf_commit,
    .set_buffer_transform = surf_set_transform,
    .set_buffer_scale = surf_set_scale,
    .damage_buffer = surf_damage,
};

static void surf_res_destroy(struct wl_resource *r) {
    struct client_surface *cs = wl_resource_get_user_data(r);
    if (!cs) return;
    if (focused_surface == cs) focused_surface = NULL;
    struct client_surface **pp = &surfaces;
    while (*pp) {
        if (*pp == cs) { *pp = cs->next; break; }
        pp = &(*pp)->next;
    }
    free(cs);
}

static void comp_create_surface(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct client_surface *cs = calloc(1, sizeof(*cs));
    cs->surface_res = wl_resource_create(c, &wl_surface_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(cs->surface_res, &surf_impl, cs, surf_res_destroy);
    cs->next = surfaces;
    surfaces = cs;
}
static void comp_create_region(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct wl_resource *reg = wl_resource_create(c, &wl_region_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(reg, &region_impl, NULL, NULL);
}
static const struct wl_compositor_interface comp_impl = { comp_create_surface, comp_create_region };
static void bind_comp(struct wl_client *c, void *d, uint32_t ver, uint32_t id) {
    (void)d;
    struct wl_resource *r = wl_resource_create(c, &wl_compositor_interface, ver < 3 ? ver : 3, id);
    wl_resource_set_implementation(r, &comp_impl, NULL, NULL);
}

static void top_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void top_set_parent(struct wl_client *c, struct wl_resource *r, struct wl_resource *p) { (void)c; (void)r; (void)p; }
static void top_set_title(struct wl_client *c, struct wl_resource *r, const char *t) { (void)c; (void)r; (void)t; }
static void top_set_app_id(struct wl_client *c, struct wl_resource *r, const char *id) {
    (void)c;
    struct client_surface *cs = wl_resource_get_user_data(r);
    if (cs && id) snprintf(cs->app_id, sizeof(cs->app_id), "%s", id);
}
static void top_show_menu(struct wl_client *c, struct wl_resource *r, struct wl_resource *s, uint32_t ser, int32_t x, int32_t y) {
    (void)c; (void)r; (void)s; (void)ser; (void)x; (void)y;
}
static void top_move(struct wl_client *c, struct wl_resource *r, struct wl_resource *s, uint32_t ser) {
    (void)c; (void)r; (void)s; (void)ser;
}
static void top_resize(struct wl_client *c, struct wl_resource *r, struct wl_resource *s, uint32_t ser, uint32_t e) {
    (void)c; (void)r; (void)s; (void)ser; (void)e;
}
static void top_set_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) {
    (void)c; (void)r; (void)w; (void)h;
}
static void top_state_noop(struct wl_client *c, struct wl_resource *r) { (void)c; (void)r; }
static void top_set_fullscreen(struct wl_client *c, struct wl_resource *r, struct wl_resource *o) {
    (void)c; (void)r; (void)o;
}
static const struct xdg_toplevel_interface top_impl = {
    top_destroy, top_set_parent, top_set_title, top_set_app_id, top_show_menu,
    top_move, top_resize, top_set_size, top_set_size,
    top_state_noop, top_state_noop, top_set_fullscreen, top_state_noop, top_state_noop
};
static void top_res_destroy(struct wl_resource *r) {
    struct client_surface *cs = wl_resource_get_user_data(r);
    if (cs && cs->toplevel_res == r) cs->toplevel_res = NULL;
}

static void xsurf_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void xsurf_get_toplevel(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct client_surface *cs = wl_resource_get_user_data(r);
    cs->toplevel_res = wl_resource_create(c, &xdg_toplevel_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(cs->toplevel_res, &top_impl, cs, top_res_destroy);
}
static void xsurf_get_popup(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *p, struct wl_resource *pos) {
    (void)c; (void)r; (void)id; (void)p; (void)pos;
}
static void xsurf_set_geom(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)c; (void)r; (void)x; (void)y; (void)w; (void)h;
}
static void xsurf_ack_conf(struct wl_client *c, struct wl_resource *r, uint32_t ser) { (void)c; (void)r; (void)ser; }
static const struct xdg_surface_interface xsurf_impl = {
    xsurf_destroy, xsurf_get_toplevel, xsurf_get_popup, xsurf_set_geom, xsurf_ack_conf
};
static void xsurf_res_destroy(struct wl_resource *r) {
    struct client_surface *cs = wl_resource_get_user_data(r);
    if (cs && cs->xdg_surface_res == r) cs->xdg_surface_res = NULL;
}

static void wm_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void wm_create_pos(struct wl_client *c, struct wl_resource *r, uint32_t id) { (void)c; (void)r; (void)id; }
static void wm_get_xdg_surface(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *surf_res) {
    struct client_surface *cs = wl_resource_get_user_data(surf_res);
    cs->xdg_surface_res = wl_resource_create(c, &xdg_surface_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(cs->xdg_surface_res, &xsurf_impl, cs, xsurf_res_destroy);
}
static void wm_pong(struct wl_client *c, struct wl_resource *r, uint32_t ser) { (void)c; (void)r; (void)ser; }
static const struct xdg_wm_base_interface wm_impl = { wm_destroy, wm_create_pos, wm_get_xdg_surface, wm_pong };
static void bind_wm(struct wl_client *c, void *d, uint32_t ver, uint32_t id) {
    (void)d;
    struct wl_resource *r = wl_resource_create(c, &xdg_wm_base_interface, ver < 1 ? ver : 1, id);
    wl_resource_set_implementation(r, &wm_impl, NULL, NULL);
}

static void set_focus_by_app_id(const char *app_id) {
    struct client_surface *target = NULL;
    if (strcmp(app_id, "none") != 0) {
        for (struct client_surface *cs = surfaces; cs; cs = cs->next) {
            if (!strcmp(cs->app_id, app_id)) { target = cs; break; }
        }
    }
    if (focused_surface && focused_surface != target) {
        struct seat_client *old_sc = get_seat_client(wl_resource_get_client(focused_surface->surface_res), 0);
        if (old_sc && old_sc->keyboard_res) {
            wl_keyboard_send_leave(old_sc->keyboard_res, ++next_serial, focused_surface->surface_res);
        }
    }
    focused_surface = target;
    if (target) {
        struct wl_client *c = wl_resource_get_client(target->surface_res);
        send_selection_to_client(c);
        struct seat_client *sc = get_seat_client(c, 0);
        if (sc && sc->keyboard_res) {
            struct wl_array keys;
            wl_array_init(&keys);
            wl_keyboard_send_enter(sc->keyboard_res, ++next_serial, target->surface_res, &keys);
            wl_array_release(&keys);
        }
    }
    wl_display_flush_clients(srv_display);
}

static int on_stdin(int fd, uint32_t mask, void *data) {
    (void)mask; (void)data;
    static char linebuf[512];
    static size_t used = 0;
    ssize_t n = read(fd, linebuf + used, sizeof(linebuf) - 1 - used);
    if (n <= 0) {
        wl_display_terminate(srv_display);
        return 0;
    }
    used += (size_t)n;
    linebuf[used] = '\0';
    char *nl;
    while ((nl = strchr(linebuf, '\n')) != NULL) {
        *nl = '\0';
        if (!strncmp(linebuf, "FOCUS ", 6)) {
            set_focus_by_app_id(linebuf + 6);
            printf("FOCUSED %s\n", linebuf + 6);
            fflush(stdout);
        } else if (!strcmp(linebuf, "REOFFER")) {
            if (focused_surface) {
                send_selection_to_client(wl_resource_get_client(focused_surface->surface_res));
                wl_display_flush_clients(srv_display);
            }
            printf("REOFFERED\n");
            fflush(stdout);
        } else if (!strcmp(linebuf, "STATS")) {
            printf("RECEIVES=%d\n", offer_receive_count);
            fflush(stdout);
        } else if (!strcmp(linebuf, "QUIT")) {
            wl_display_terminate(srv_display);
            return 0;
        }
        size_t rest = used - (size_t)(nl - linebuf + 1);
        memmove(linebuf, nl + 1, rest + 1);
        used = rest;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    srv_display = wl_display_create();
    if (!srv_display) return 1;
    wl_display_init_shm(srv_display);
    wl_display_add_shm_format(srv_display, WL_SHM_FORMAT_ABGR8888);
    wl_global_create(srv_display, &wl_compositor_interface, 3, NULL, bind_comp);
    wl_global_create(srv_display, &xdg_wm_base_interface, 1, NULL, bind_wm);
    wl_global_create(srv_display, &wl_seat_interface, 3, NULL, bind_seat);
    wl_global_create(srv_display, &wl_data_device_manager_interface, 3, NULL, bind_ddm);
    if (wl_display_add_socket(srv_display, argv[1]) != 0) return 1;
    wl_event_loop_add_fd(wl_display_get_event_loop(srv_display), STDIN_FILENO, WL_EVENT_READABLE, on_stdin, NULL);
    printf("COMPOSITOR_READY\n");
    fflush(stdout);
    wl_display_run(srv_display);
    wl_display_destroy(srv_display);
    return 0;
}
'''

WL_CLIP_HELPER_C = r'''
#define _GNU_SOURCE
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static struct wl_display *dpy;
static struct wl_compositor *comp;
static struct xdg_wm_base *wm;
static struct wl_seat *seat;
static struct wl_keyboard *kb;
static struct wl_data_device_manager *ddm;
static struct wl_data_device *dd;
static struct wl_surface *surf;
static struct xdg_surface *xsurf;
static struct xdg_toplevel *top;
static struct wl_data_source *own_src;
static struct wl_data_offer *cur_offer, *pending_offer;

static uint32_t last_serial = 1;
static int configured = 0;
static char *src_plain = NULL;
static size_t src_plain_len = 0;
static char *src_html = NULL;
static size_t src_html_len = 0;
static char *src_uri = NULL;
static size_t src_uri_len = 0;

static void write_all_nonblock(int fd, const char *buf, size_t len) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    size_t off = 0;
    while (off < len) {
        struct pollfd p = { .fd = fd, .events = POLLOUT, .revents = 0 };
        if (poll(&p, 1, 3000) <= 0) break;
        ssize_t n = write(fd, buf + off, len - off);
        if (n > 0) off += (size_t)n;
        else if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        else break;
    }
    close(fd);
}

static void src_target(void *d, struct wl_data_source *s, const char *m) { (void)d; (void)s; (void)m; }
static void src_send(void *d, struct wl_data_source *s, const char *m, int32_t fd) {
    (void)d; (void)s;
    if (!m) { close(fd); return; }
    if (!strcmp(m, "text/plain;charset=utf-8") || !strcmp(m, "text/plain")) {
        write_all_nonblock(fd, src_plain ? src_plain : "", src_plain_len);
    } else if (!strcmp(m, "text/html")) {
        write_all_nonblock(fd, src_html ? src_html : "", src_html_len);
    } else if (!strcmp(m, "text/uri-list")) {
        write_all_nonblock(fd, src_uri ? src_uri : "", src_uri_len);
    } else {
        close(fd);
    }
}
static void src_cancelled(void *d, struct wl_data_source *s) {
    (void)d;
    if (own_src == s) own_src = NULL;
    wl_data_source_destroy(s);
}
static void src_dnd_noop(void *d, struct wl_data_source *s) { (void)d; (void)s; }
static void src_act_noop(void *d, struct wl_data_source *s, uint32_t a) { (void)d; (void)s; (void)a; }
static const struct wl_data_source_listener src_l = {
    src_target, src_send, src_cancelled, src_dnd_noop, src_dnd_noop, src_act_noop
};

static void off_offer(void *d, struct wl_data_offer *o, const char *m) { (void)d; (void)o; (void)m; }
static void off_u32(void *d, struct wl_data_offer *o, uint32_t v) { (void)d; (void)o; (void)v; }
static const struct wl_data_offer_listener off_l = { off_offer, off_u32, off_u32 };

static void dd_offer(void *d, struct wl_data_device *dev, struct wl_data_offer *id) {
    (void)d; (void)dev;
    if (pending_offer) wl_data_offer_destroy(pending_offer);
    pending_offer = id;
    if (id) wl_data_offer_add_listener(id, &off_l, NULL);
}
static void dd_enter(void *d, struct wl_data_device *dev, uint32_t s, struct wl_surface *su, wl_fixed_t x, wl_fixed_t y, struct wl_data_offer *id) {
    (void)d; (void)dev; (void)s; (void)su; (void)x; (void)y; (void)id;
}
static void dd_leave(void *d, struct wl_data_device *dev) { (void)d; (void)dev; }
static void dd_motion(void *d, struct wl_data_device *dev, uint32_t t, wl_fixed_t x, wl_fixed_t y) { (void)d; (void)dev; (void)t; (void)x; (void)y; }
static void dd_drop(void *d, struct wl_data_device *dev) { (void)d; (void)dev; }
static void dd_sel(void *d, struct wl_data_device *dev, struct wl_data_offer *id) {
    (void)d; (void)dev;
    if (cur_offer && cur_offer != id) wl_data_offer_destroy(cur_offer);
    cur_offer = id;
    if (pending_offer == id) pending_offer = NULL;
}
static const struct wl_data_device_listener dd_l = { dd_offer, dd_enter, dd_leave, dd_motion, dd_drop, dd_sel };

static void kb_keymap(void *d, struct wl_keyboard *k, uint32_t f, int fd, uint32_t s) { (void)d; (void)k; (void)f; (void)s; close(fd); }
static void kb_enter(void *d, struct wl_keyboard *k, uint32_t ser, struct wl_surface *su, struct wl_array *keys) {
    (void)d; (void)k; (void)su; (void)keys; last_serial = ser;
}
static void kb_leave(void *d, struct wl_keyboard *k, uint32_t ser, struct wl_surface *su) { (void)d; (void)k; (void)ser; (void)su; }
static void kb_key(void *d, struct wl_keyboard *k, uint32_t ser, uint32_t t, uint32_t key, uint32_t st) {
    (void)d; (void)k; (void)t; (void)key; (void)st; last_serial = ser;
}
static void kb_mod(void *d, struct wl_keyboard *k, uint32_t ser, uint32_t dep, uint32_t lat, uint32_t lck, uint32_t grp) {
    (void)d; (void)k; (void)ser; (void)dep; (void)lat; (void)lck; (void)grp;
}
static const struct wl_keyboard_listener kb_l = {
    .keymap = kb_keymap, .enter = kb_enter, .leave = kb_leave, .key = kb_key, .modifiers = kb_mod
};

static void seat_caps(void *d, struct wl_seat *s, uint32_t caps) {
    (void)d;
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !kb) {
        kb = wl_seat_get_keyboard(s);
        wl_keyboard_add_listener(kb, &kb_l, NULL);
    }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener seat_l = { seat_caps, seat_name };

static void wm_ping(void *d, struct xdg_wm_base *w, uint32_t s) { (void)d; xdg_wm_base_pong(w, s); }
static const struct xdg_wm_base_listener wm_l = { wm_ping };
static void xsurf_conf(void *d, struct xdg_surface *xs, uint32_t s) { (void)d; xdg_surface_ack_configure(xs, s); configured = 1; }
static const struct xdg_surface_listener xsurf_l = { xsurf_conf };
static void top_conf(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *st) { (void)d; (void)t; (void)w; (void)h; (void)st; }
static void top_close(void *d, struct xdg_toplevel *t) { (void)d; (void)t; }
static const struct xdg_toplevel_listener top_l = { .configure = top_conf, .close = top_close };

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
    (void)d;
    if (!strcmp(iface, "wl_compositor")) comp = wl_registry_bind(r, name, &wl_compositor_interface, ver < 3 ? ver : 3);
    else if (!strcmp(iface, "xdg_wm_base")) { wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 1); xdg_wm_base_add_listener(wm, &wm_l, NULL); }
    else if (!strcmp(iface, "wl_seat")) { seat = wl_registry_bind(r, name, &wl_seat_interface, ver < 3 ? ver : 3); wl_seat_add_listener(seat, &seat_l, NULL); }
    else if (!strcmp(iface, "wl_data_device_manager")) ddm = wl_registry_bind(r, name, &wl_data_device_manager_interface, ver < 3 ? ver : 3);
}
static void reg_rem(void *d, struct wl_registry *r, uint32_t name) { (void)d; (void)r; (void)name; }
static const struct wl_registry_listener reg_l = { reg_global, reg_rem };

static char *make_pattern(const char *tag, size_t target_len) {
    char *out = malloc(target_len + 64);
    size_t w = 0;
    int idx = 0;
    while (w < target_len) {
        int n = snprintf(out + w, target_len + 64 - w, "[%s:%d:0123456789abcdef]", tag, idx++);
        w += (size_t)n;
    }
    out[target_len] = '\0';
    return out;
}

static char *read_offer_mime(const char *mime, size_t *out_len, int early_close) {
    wl_display_roundtrip(dpy);
    if (!cur_offer) return NULL;
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0) return NULL;
    wl_data_offer_receive(cur_offer, mime, pfd[1]);
    close(pfd[1]);
    wl_display_flush(dpy);

    if (early_close) {
        char one;
        struct pollfd pf[2] = {
            { .fd = wl_display_get_fd(dpy), .events = POLLIN, .revents = 0 },
            { .fd = pfd[0], .events = POLLIN, .revents = 0 },
        };
        for (int i = 0; i < 40; i++) {
            poll(pf, 2, 50);
            if (pf[0].revents & POLLIN) wl_display_dispatch(dpy);
            if (pf[1].revents & (POLLIN | POLLHUP)) {
                ssize_t r = read(pfd[0], &one, 1);
                (void)r;
                break;
            }
        }
        close(pfd[0]);
        *out_len = 0;
        return strdup("EARLY_CLOSED");
    }

    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    for (;;) {
        wl_display_dispatch_pending(dpy);
        wl_display_flush(dpy);
        struct pollfd pf[2] = {
            { .fd = wl_display_get_fd(dpy), .events = POLLIN, .revents = 0 },
            { .fd = pfd[0], .events = POLLIN, .revents = 0 },
        };
        int rc = poll(pf, 2, 3000);
        if (rc <= 0) break;
        if (pf[0].revents & POLLIN) wl_display_dispatch(dpy);
        if (pf[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            char tmp[16384];
            ssize_t n = read(pfd[0], tmp, sizeof(tmp));
            if (n > 0) {
                while (len + (size_t)n + 1 > cap) {
                    cap *= 2;
                    buf = realloc(buf, cap);
                }
                memcpy(buf + len, tmp, (size_t)n);
                len += (size_t)n;
            } else if (n == 0) {
                break;
            } else if (errno != EAGAIN && errno != EINTR) {
                break;
            }
        }
    }
    close(pfd[0]);
    buf[len] = '\0';
    *out_len = len;
    return buf;
}

static void publish_helper_source(int offer_plain, int offer_html, int offer_uri) {
    if (own_src) { wl_data_source_destroy(own_src); own_src = NULL; }
    own_src = wl_data_device_manager_create_data_source(ddm);
    wl_data_source_add_listener(own_src, &src_l, NULL);
    if (offer_plain) wl_data_source_offer(own_src, "text/plain;charset=utf-8");
    if (offer_html) wl_data_source_offer(own_src, "text/html");
    if (offer_uri) wl_data_source_offer(own_src, "text/uri-list");
    wl_data_device_set_selection(dd, own_src, last_serial);
    wl_display_roundtrip(dpy);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    dpy = wl_display_connect(NULL);
    if (!dpy) return 1;
    struct wl_registry *reg = wl_display_get_registry(dpy);
    wl_registry_add_listener(reg, &reg_l, NULL);
    wl_display_roundtrip(dpy);
    dd = wl_data_device_manager_get_data_device(ddm, seat);
    wl_data_device_add_listener(dd, &dd_l, NULL);
    surf = wl_compositor_create_surface(comp);
    xsurf = xdg_wm_base_get_xdg_surface(wm, surf);
    xdg_surface_add_listener(xsurf, &xsurf_l, NULL);
    top = xdg_surface_get_toplevel(xsurf);
    xdg_toplevel_add_listener(top, &top_l, NULL);
    xdg_toplevel_set_app_id(top, "org.saildroid.helper");
    wl_surface_commit(surf);
    while (!configured) wl_display_dispatch(dpy);
    wl_display_roundtrip(dpy);
    printf("HELPER_READY\n");
    fflush(stdout);

    for (;;) {
        wl_display_dispatch_pending(dpy);
        wl_display_flush(dpy);
        struct pollfd pf[2] = {
            { .fd = wl_display_get_fd(dpy), .events = POLLIN, .revents = 0 },
            { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 },
        };
        if (poll(pf, 2, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pf[0].revents & POLLIN) {
            if (wl_display_dispatch(dpy) < 0) break;
        }
        if (pf[1].revents & (POLLIN | POLLHUP)) {
            static char cmd[1024];
            if (!fgets(cmd, sizeof(cmd), stdin)) break;
            size_t cl = strlen(cmd);
            while (cl > 0 && (cmd[cl - 1] == '\n' || cmd[cl - 1] == '\r')) cmd[--cl] = '\0';
            if (!strcmp(cmd, "QUIT")) break;
            if (!strncmp(cmd, "SET_UTF8 ", 9)) {
                free(src_plain);
                src_plain = strdup(cmd + 9);
                src_plain_len = strlen(src_plain);
                publish_helper_source(1, 0, 0);
                printf("HELPER_SET\n");
                fflush(stdout);
            } else if (!strncmp(cmd, "SET_URI ", 8)) {
                free(src_uri);
                src_uri = malloc(strlen(cmd + 8) + 32);
                sprintf(src_uri, "# comment line\r\n%s\r\n", cmd + 8);
                src_uri_len = strlen(src_uri);
                publish_helper_source(0, 0, 1);
                printf("HELPER_SET_URI\n");
                fflush(stdout);
            } else if (!strncmp(cmd, "SET_LARGE ", 10)) {
                char tag[64];
                size_t sz = 0;
                sscanf(cmd + 10, "%63s %zu", tag, &sz);
                free(src_plain);
                src_plain = make_pattern(tag, sz);
                src_plain_len = sz;
                publish_helper_source(1, 0, 0);
                printf("HELPER_SET_LARGE\n");
                fflush(stdout);
            } else if (!strncmp(cmd, "READ ", 5)) {
                size_t len = 0;
                char *data = read_offer_mime(cmd + 5, &len, 0);
                printf("READ_OK len=%zu data=%s\n", len, data ? data : "");
                fflush(stdout);
                free(data);
            } else if (!strncmp(cmd, "READ_LARGE ", 11)) {
                char mime[64], tag[64];
                size_t sz = 0;
                sscanf(cmd + 11, "%63s %63s %zu", mime, tag, &sz);
                size_t len = 0;
                char *data = read_offer_mime(mime, &len, 0);
                char *expected = make_pattern(tag, sz);
                int ok = data && len == sz && memcmp(data, expected, sz) == 0;
                printf("READ_LARGE_RESULT ok=%d len=%zu\n", ok, len);
                fflush(stdout);
                free(data);
                free(expected);
            } else if (!strncmp(cmd, "READ_EARLY_CLOSE ", 17)) {
                size_t len = 0;
                char *data = read_offer_mime(cmd + 17, &len, 1);
                printf("EARLY_CLOSE_DONE\n");
                fflush(stdout);
                free(data);
            }
        }
    }
    wl_display_disconnect(dpy);
    return 0;
}
'''


def build_window_so(out_dir: Path, jni_include: Path) -> Path:
    wayland_flags = subprocess.check_output(
        ['pkg-config', '--cflags', '--libs', 'wayland-client', 'libpng'], text=True
    ).split()
    xdg_xml = '/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml'
    subprocess.run(['wayland-scanner', 'client-header', xdg_xml, str(out_dir / 'xdg-shell-client-protocol.h')], check=True)
    subprocess.run(['wayland-scanner', 'private-code', xdg_xml, str(out_dir / 'xdg-shell-protocol.c')], check=True)
    vp_xml = '/usr/share/wayland-protocols/stable/viewporter/viewporter.xml'
    subprocess.run(['wayland-scanner', 'client-header', vp_xml, str(out_dir / 'viewporter-client-protocol.h')], check=True)
    subprocess.run(['wayland-scanner', 'private-code', vp_xml, str(out_dir / 'viewporter-protocol.c')], check=True)
    surf_xml = str(REPO / 'native/window/surface-extension.xml')
    subprocess.run(['wayland-scanner', 'client-header', surf_xml, str(out_dir / 'surface-extension-client-protocol.h')], check=True)
    subprocess.run(['wayland-scanner', 'private-code', surf_xml, str(out_dir / 'surface-extension-protocol.c')], check=True)
    target = out_dir / 'libsdwindow.so'
    subprocess.run([
        'gcc', '-shared', '-fPIC', '-O2', '-Wall',
        '-o', str(target),
        str(REPO / 'native/window/sdwindow.c'),
        str(REPO / 'native/window/sdframegrant.c'),
        str(REPO / 'native/window/sdsyncobj.c'),
        str(REPO / 'native/window/sdtiming.c'),
        str(REPO / 'native/window/sdwebview-dmabuf.c'),
        str(REPO / 'native/window/sdclipboard.c'),
        str(REPO / 'native/window/sdgpu-graveyard.c'),
        str(REPO / 'native/window/native-display-events.c'),
        str(REPO / 'native/hwui/sd-hwui-host.c'),
        str(REPO / 'native/hwui/sd-hwui-background.c'),
        str(REPO / 'native/window/sdcontrol.c'),
        str(REPO / 'native/window/sdactivate.c'),
        str(REPO / 'native/window/sdwlproxy.c'),
        str(out_dir / 'xdg-shell-protocol.c'),
        str(out_dir / 'viewporter-protocol.c'),
        str(out_dir / 'surface-extension-protocol.c'),
        f'-I{out_dir}', f'-I{jni_include}', f'-I{jni_include / "linux"}',
        *wayland_flags, '-pthread', '-ldl',
    ], check=True)
    return target


def build_clip_fixtures(out_dir: Path) -> tuple[Path, Path]:
    xdg_xml = '/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml'
    if not (out_dir / 'xdg-shell-client-protocol.h').is_file():
        subprocess.run(['wayland-scanner', 'client-header', xdg_xml, str(out_dir / 'xdg-shell-client-protocol.h')], check=True)
    if not (out_dir / 'xdg-shell-protocol.c').is_file():
        subprocess.run(['wayland-scanner', 'private-code', xdg_xml, str(out_dir / 'xdg-shell-protocol.c')], check=True)
    subprocess.run(['wayland-scanner', 'server-header', xdg_xml, str(out_dir / 'xdg-shell-server-protocol.h')], check=True)

    srv_flags = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'wayland-server'], text=True).split()
    cli_flags = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'wayland-client'], text=True).split()

    comp_src = out_dir / 'wl_clip_compositor.c'
    comp_bin = out_dir / 'wl_clip_compositor'
    comp_src.write_text(WL_CLIP_COMPOSITOR_C, encoding='utf-8')
    subprocess.run([
        'gcc', '-O2', '-Wall', '-Wextra',
        str(comp_src), str(out_dir / 'xdg-shell-protocol.c'),
        f'-I{out_dir}', *srv_flags, '-o', str(comp_bin),
    ], check=True)

    helper_src = out_dir / 'wl_clip_helper.c'
    helper_bin = out_dir / 'wl_clip_helper'
    helper_src.write_text(WL_CLIP_HELPER_C, encoding='utf-8')
    subprocess.run([
        'gcc', '-O2', '-Wall', '-Wextra',
        str(helper_src), str(out_dir / 'xdg-shell-protocol.c'),
        f'-I{out_dir}', *cli_flags, '-o', str(helper_bin),
    ], check=True)
    return comp_bin, helper_bin


def send_cmd(proc: subprocess.Popen, line: str, timeout: float = 5.0) -> str:
    assert proc.stdin is not None and proc.stdout is not None
    proc.stdin.write(line + '\n')
    proc.stdin.flush()
    ready, _, _ = select.select([proc.stdout], [], [], timeout)
    if not ready:
        err = ''
        if proc.poll() is not None and proc.stderr:
            err = proc.stderr.read()
        raise TimeoutError(f'Timed out waiting for response to {line!r} (poll={proc.poll()}): {err}')
    reply = proc.stdout.readline()
    if not reply:
        err = proc.stderr.read() if proc.stderr else ''
        raise RuntimeError(f'Process exited on {line!r}: {err}')
    return reply.rstrip('\r\n')


def wait_line(proc: subprocess.Popen, expected: str, timeout: float = 5.0) -> None:
    assert proc.stdout is not None
    ready, _, _ = select.select([proc.stdout], [], [], timeout)
    if not ready:
        raise TimeoutError(f'Timed out waiting for {expected!r}')
    got = proc.stdout.readline().rstrip('\r\n')
    if got != expected:
        err = proc.stderr.read() if (proc.poll() is not None and proc.stderr) else ''
        raise RuntimeError(f'Expected {expected!r}, got {got!r}: {err}')


def run_wayland_clipboard_suite(
    work: Path,
    runtime_dir: Path,
    java: Path,
    classpath: str,
    window_so: Path,
) -> None:
    comp_bin, helper_bin = build_clip_fixtures(work)
    clip_socket = 'wayland-sdclip'
    clip_err_file = work / 'clip-probe.stderr'
    env = dict(
        os.environ,
        XDG_RUNTIME_DIR=str(runtime_dir),
        WAYLAND_DISPLAY=clip_socket,
        SAILDROID_DIRECT_SHM='1',
    )
    env.pop('SAILDROID_HWUI', None)

    comp = subprocess.Popen(
        [str(comp_bin), clip_socket],
        env=env,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    helper = None
    probe = None
    clip_err_handle = clip_err_file.open('w+', encoding='utf-8')
    try:
        wait_line(comp, 'COMPOSITOR_READY')

        probe = subprocess.Popen(
            [
                str(java),
                '-Dsaidroid.package=org.saildroid.clipprobe',
                '-cp', classpath,
                'WaylandHeadlessProbe',
                str(window_so),
                'clipboard',
            ],
            env=env,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=clip_err_handle,
            text=True,
        )
        wait_line(probe, 'READY')

        helper = subprocess.Popen(
            [str(helper_bin)],
            env=env,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        wait_line(helper, 'HELPER_READY')

        # (f) Selection set BEFORE focus -> kept pending, then re-asserted on keyboard_enter focus.
        r = send_cmd(probe, 'SET_PLAIN pending-before-focus')
        assert r.startswith('OK '), r
        assert send_cmd(comp, 'FOCUS org.saildroid.clipprobe') == 'FOCUSED org.saildroid.clipprobe'
        time.sleep(0.05)
        assert send_cmd(comp, 'FOCUS org.saildroid.helper') == 'FOCUSED org.saildroid.helper'
        got_f = send_cmd(helper, 'READ text/plain;charset=utf-8')
        assert got_f == 'READ_OK len=20 data=pending-before-focus', got_f

        # (a) Helper sets text/plain;charset=utf-8 "héllo 世界" -> libsdwindow delivers exact text.
        assert send_cmd(helper, 'SET_UTF8 héllo 世界') == 'HELPER_SET'
        assert send_cmd(comp, 'FOCUS org.saildroid.clipprobe') == 'FOCUSED org.saildroid.clipprobe'
        got_a = send_cmd(probe, 'WAIT_TEXT héllo 世界')
        assert got_a.startswith('MATCH '), got_a

        # Also verify text/uri-list coercion to plain text without granting file:// paths.
        assert send_cmd(comp, 'FOCUS org.saildroid.helper') == 'FOCUSED org.saildroid.helper'
        assert send_cmd(helper, 'SET_URI https://sailfishos.org/docs') == 'HELPER_SET_URI'
        assert send_cmd(comp, 'FOCUS org.saildroid.clipprobe') == 'FOCUSED org.saildroid.clipprobe'
        got_uri = send_cmd(probe, 'WAIT_TEXT https://sailfishos.org/docs')
        assert got_uri.startswith('MATCH '), got_uri

        # (b) libsdwindow sets selection -> helper reads both plain text and HTML exactly.
        assert send_cmd(probe, 'SET_HTML Plain café 世界 😀|<b>Rich café 世界 😀</b>').startswith('OK ')
        assert send_cmd(comp, 'FOCUS org.saildroid.helper') == 'FOCUSED org.saildroid.helper'
        got_b_plain = send_cmd(helper, 'READ text/plain;charset=utf-8')
        got_b_html = send_cmd(helper, 'READ text/html')
        assert 'data=Plain café 世界 😀' in got_b_plain, got_b_plain
        assert 'data=<b>Rich café 世界 😀</b>' in got_b_html, got_b_html

        # (c) Same process sets selection then receives its own offer: no read, no deadlock, self_offer logged.
        assert send_cmd(comp, 'FOCUS org.saildroid.clipprobe') == 'FOCUSED org.saildroid.clipprobe'
        before_stats = int(send_cmd(comp, 'STATS').split('=')[1])
        r_self = send_cmd(probe, 'SET_PLAIN self-offer-guard')
        before_changes = int(r_self.split('=')[1])
        assert send_cmd(comp, 'REOFFER') == 'REOFFERED'
        assert send_cmd(comp, 'FOCUS none') == 'FOCUSED none'
        assert send_cmd(comp, 'FOCUS org.saildroid.clipprobe') == 'FOCUSED org.saildroid.clipprobe'
        time.sleep(0.05)
        after_stats = int(send_cmd(comp, 'STATS').split('=')[1])
        after_changes = int(send_cmd(probe, 'CHANGES').split('=')[1])
        assert after_stats == before_stats, (
            f'Self-offer triggered unexpected wl_data_offer.receive ({before_stats} -> {after_stats})'
        )
        assert after_changes == before_changes, (
            f'Self-offer triggered spurious listener callback ({before_changes} -> {after_changes})'
        )

        # (d) 900 KiB payload in both directions finishes within 2 s.
        size_900k = 900 * 1024
        t0 = time.monotonic()
        assert send_cmd(probe, f'SET_LARGE sd2sf {size_900k}').startswith('OK ')
        assert send_cmd(comp, 'FOCUS org.saildroid.helper') == 'FOCUSED org.saildroid.helper'
        got_d1 = send_cmd(helper, f'READ_LARGE text/plain;charset=utf-8 sd2sf {size_900k}', timeout=3.0)
        assert got_d1 == f'READ_LARGE_RESULT ok=1 len={size_900k}', got_d1

        assert send_cmd(helper, f'SET_LARGE sf2sd {size_900k}') == 'HELPER_SET_LARGE'
        assert send_cmd(comp, 'FOCUS org.saildroid.clipprobe') == 'FOCUSED org.saildroid.clipprobe'
        got_d2 = send_cmd(probe, f'WAIT_LARGE sf2sd {size_900k}', timeout=3.0)
        assert got_d2.startswith('MATCH_LARGE '), got_d2
        elapsed_900k = time.monotonic() - t0
        assert elapsed_900k < 2.0, f'900 KiB bidirectional clipboard took {elapsed_900k:.2f}s (>= 2.0s)'

        # (e) Reader closes early -> no SIGPIPE crash, subsequent clip round-trip still works.
        assert send_cmd(probe, f'SET_LARGE epipe {256 * 1024}').startswith('OK ')
        assert send_cmd(comp, 'FOCUS org.saildroid.helper') == 'FOCUSED org.saildroid.helper'
        assert send_cmd(helper, 'READ_EARLY_CLOSE text/plain;charset=utf-8') == 'EARLY_CLOSE_DONE'
        time.sleep(0.05)
        assert probe.poll() is None, 'libsdwindow crashed on early reader close (SIGPIPE)'

        assert send_cmd(helper, 'SET_UTF8 alive-after-epipe') == 'HELPER_SET'
        assert send_cmd(comp, 'FOCUS org.saildroid.clipprobe') == 'FOCUSED org.saildroid.clipprobe'
        assert send_cmd(probe, 'WAIT_TEXT alive-after-epipe').startswith('MATCH ')

        assert send_cmd(probe, 'STOP') == 'STOPPED'
        probe.wait(timeout=5)
        if helper.stdin:
            helper.stdin.write('QUIT\n')
            helper.stdin.flush()
        helper.wait(timeout=3)
        if comp.stdin:
            comp.stdin.write('QUIT\n')
            comp.stdin.flush()
        comp.wait(timeout=3)

        clip_err_handle.flush()
        clip_stderr = clip_err_file.read_text(encoding='utf-8')
        assert 'SDCLIPBOARD=wayland_pending|seq=1|' in clip_stderr, (
            f'Expected pre-focus pending log in stderr:\n{clip_stderr}'
        )
        assert 'SDCLIPBOARD=self_offer|' in clip_stderr, (
            f'Expected SDCLIPBOARD=self_offer in stderr:\n{clip_stderr}'
        )
        assert 'SDCLIPBOARD=send_epipe|' in clip_stderr, (
            f'Expected SDCLIPBOARD=send_epipe on early reader close:\n{clip_stderr}'
        )
    finally:
        clip_err_handle.close()
        for p in (probe, helper, comp):
            if p is not None and p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait(timeout=2)


def run_wayland_graveyard_protocol_suite(work: Path, runtime_dir: Path, weston: str, window_so: Path) -> None:
    """S16 headless Weston WAYLAND_DEBUG=client protocol verification for GPU graveyard."""
    runner_c = work / 'graveyard_runner.c'
    runner_bin = work / 'graveyard_runner'
    runner_c.write_text(
        '#include <dlfcn.h>\n'
        '#include <stdio.h>\n'
        'int main(int argc, char **argv) {\n'
        '  if (argc < 2 || argc > 3) return 2;\n'
        '  const char *sym = (argc == 3) ? argv[2] : "sd_window_test_run_graveyard_shm_cycle";\n'
        '  void *h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);\n'
        '  if (!h) { fprintf(stderr, "dlopen: %s\\n", dlerror()); return 3; }\n'
        '  int (*fn)(void) = dlsym(h, sym);\n'
        '  if (!fn) { fprintf(stderr, "dlsym missing %s\\n", sym); return 4; }\n'
        '  int rc = fn();\n'
        '  printf("GRAVEYARD_WIRE_RC=%d\\n", rc);\n'
        '  return rc == 0 ? 0 : 5;\n'
        '}\n',
        encoding='utf-8',
    )
    subprocess.run(['gcc', '-O2', '-Wall', '-Wextra', '-o', str(runner_bin), str(runner_c), '-ldl'], check=True)

    socket_name = 'wayland-sdgraveyard'
    env = dict(
        os.environ,
        XDG_RUNTIME_DIR=str(runtime_dir),
        WAYLAND_DISPLAY=socket_name,
        WAYLAND_DEBUG='client',
    )
    env.pop('SAILDROID_HWUI', None)
    compositor = subprocess.Popen(
        [
            weston,
            '--backend=headless',
            '--renderer=pixman',
            f'--socket={socket_name}',
            '--idle-time=0',
            '--no-config',
            '--width=240',
            '--height=320',
        ],
        env={k: v for k, v in env.items() if k != 'WAYLAND_DEBUG'},
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        socket_path = runtime_dir / socket_name
        deadline = time.monotonic() + 8.0
        while time.monotonic() < deadline:
            if compositor.poll() is not None:
                err = compositor.stderr.read() if compositor.stderr else ''
                raise RuntimeError(f'weston exited early ({compositor.returncode}): {err}')
            if socket_path.exists():
                break
            time.sleep(0.05)
        else:
            raise TimeoutError('Timed out waiting for graveyard headless Weston socket')

        res = subprocess.run(
            [str(runner_bin), str(window_so)],
            env=env,
            capture_output=True,
            text=True,
            timeout=15,
        )
        if res.returncode != 0:
            raise RuntimeError(f'graveyard_runner failed ({res.returncode}):\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}')

        subsurface_surfaces: dict[int, int] = {}
        buf_to_surf: dict[int, int] = {}
        surf_last_attach: dict[int, int | None] = {}
        surf_detached_at_line: dict[int, int] = {}
        parent_frame_cbs: dict[int, int] = {}
        parent_frame_done_lines: list[int] = []
        verified_destroys = 0

        re_sub = re.compile(r'wl_subcompositor@\d+\.get_subsurface\(new id wl_subsurface@\d+, wl_surface@(\d+), wl_surface@(\d+)\)')
        re_attach = re.compile(r'-> wl_surface@(\d+)\.attach\((nil|wl_buffer@(\d+)),')
        re_commit = re.compile(r'-> wl_surface@(\d+)\.commit\(\)')
        re_frame = re.compile(r'-> wl_surface@(\d+)\.frame\(new id wl_callback@(\d+)\)')
        re_cb_done = re.compile(r'wl_callback@(\d+)\.done\(')
        re_buf_destroy = re.compile(r'-> wl_buffer@(\d+)\.destroy\(\)')

        lines = res.stderr.splitlines()
        parent_surf: int | None = None
        for idx, line in enumerate(lines):
            m = re_sub.search(line)
            if m:
                child_s, par_s = int(m.group(1)), int(m.group(2))
                subsurface_surfaces[child_s] = par_s
                parent_surf = par_s
                continue
            m = re_attach.search(line)
            if m:
                sid = int(m.group(1))
                if m.group(2) == 'nil':
                    surf_last_attach[sid] = None
                else:
                    bid = int(m.group(3))
                    surf_last_attach[sid] = bid
                    if sid in subsurface_surfaces:
                        buf_to_surf[bid] = sid
                continue
            m = re_commit.search(line)
            if m:
                sid = int(m.group(1))
                if sid in subsurface_surfaces and surf_last_attach.get(sid) is None:
                    surf_detached_at_line.setdefault(sid, idx)
                continue
            m = re_frame.search(line)
            if m:
                sid, cbid = int(m.group(1)), int(m.group(2))
                if parent_surf is not None and sid == parent_surf:
                    parent_frame_cbs[cbid] = idx
                continue
            m = re_cb_done.search(line)
            if m:
                cbid = int(m.group(1))
                if cbid in parent_frame_cbs:
                    parent_frame_done_lines.append(idx)
                continue
            m = re_buf_destroy.search(line)
            if m:
                bid = int(m.group(1))
                if bid in buf_to_surf:
                    sid = buf_to_surf[bid]
                    detach_line = surf_detached_at_line.get(sid)
                    assert detach_line is not None and detach_line < idx, (
                        f'wl_buffer@{bid}.destroy() at line {idx} occurred before wl_surface@{sid} attach(nil)+commit!'
                    )
                    frames_after_detach = sum(1 for ln in parent_frame_done_lines if detach_line < ln < idx)
                    assert frames_after_detach >= 3, (
                        f'wl_buffer@{bid}.destroy() at line {idx} had only {frames_after_detach} parent frame callbacks '
                        f'after detach line {detach_line} (need >= 3)!'
                    )
                    verified_destroys += 1

        assert verified_destroys >= 2, f'Expected >=2 graveyard wl_buffer destroys verified, got {verified_destroys}:\n{res.stderr}'
        assert 'SDHWUI=surface_reaped|id=1|' in res.stderr and 'fence_frames=3|' in res.stderr, (
            f'Missing SDHWUI=surface_reaped log:\n{res.stderr}'
        )
        original = re.search(r'SDTEST=startup-parent\|buffer=(\d+)',res.stderr)
        assert original and parent_surf is not None, res.stderr
        first_app = next(i for i,line in enumerate(lines) if 'SDHWUI=first_app_frame_presented|' in line)
        startup_replaced = next(i for i,line in enumerate(lines) if 'SDHOST=startup_backdrop_replaced|wayland=shm' in line)
        assert startup_replaced < first_app, res.stderr
        parent_attachments = [int(match.group(3)) for line in lines[:startup_replaced]
                              if (match:=re_attach.search(line)) and int(match.group(1))==parent_surf and match.group(3)]
        assert int(original[1]) in parent_attachments and parent_attachments[-1]!=int(original[1]),res.stderr
        backdrop=parent_attachments[-1]
        assert re.search(rf'create_buffer\(new id wl_buffer@{backdrop}, \d+, \d+, \d+, \d+, 1\)',res.stderr),res.stderr
        assert not any((match:=re_attach.search(line)) and int(match.group(1))==parent_surf and match.group(3)==original[1]
                       for line in lines[first_app:]), res.stderr

        cover = re.search(r'SDTEST=resume-cover\|buffer=(\d+)', res.stderr)
        assert cover, res.stderr
        held = next(i for i, line in enumerate(lines) if 'SDTEST=cover-held-before-visible-frame' in line)
        restored = next(i for i, line in enumerate(lines) if
                        'SDCOVER=foreground-backdrop-restored|wayland=shm|cpu_copy=0|visible_frame=1' in line)
        assert held < restored, res.stderr
        after = [int(m.group(3)) for line in lines[first_app:held]
                 if (m:=re_attach.search(line)) and int(m.group(1))==parent_surf and m.group(3)]
        assert after and after[-1]==int(cover[1]), res.stderr
        if not any((m:=re_attach.search(line)) and int(m.group(1))==parent_surf
                   and m.group(3)==str(backdrop) for line in lines[held:restored]):
            raise AssertionError(res.stderr)

        restack_res = subprocess.run(
            [str(runner_bin), str(window_so), 'sd_window_test_run_legacy_restack_policy'],
            env={k: v for k, v in env.items() if k != 'WAYLAND_DEBUG'},
            capture_output=True,
            text=True,
            timeout=15,
        )
        if restack_res.returncode != 0:
            raise RuntimeError(
                f'legacy_restack_policy failed ({restack_res.returncode}):\n'
                f'STDOUT:\n{restack_res.stdout}\nSTDERR:\n{restack_res.stderr}'
            )
        assert 'SDTEST=legacy-restack-policy|rc=0|' in restack_res.stderr, restack_res.stderr
        assert restack_res.stderr.count('SDHWUI=layer_restack|id=1|') == 1, (
            f'Expected exactly 1 onscreen restack for id=1:\n{restack_res.stderr}'
        )
    finally:
        if compositor.poll() is None:
            compositor.terminate()
            try:
                compositor.wait(timeout=3)
            except subprocess.TimeoutExpired:
                compositor.kill()
                compositor.wait(timeout=2)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--framework', type=Path, required=True)
    parser.add_argument('--classes', type=Path, required=True)
    parser.add_argument('--jni-include', type=Path, required=True)
    parser.add_argument('--window-so', type=Path, default=None)
    args = parser.parse_args()

    weston = shutil.which('weston')
    if not weston:
        raise SystemExit('ERROR: weston is required')

    java_home = args.jni_include.resolve().parent
    javac = java_home / 'bin/javac'
    java = java_home / 'bin/java'

    with tempfile.TemporaryDirectory(prefix='sd-wl-headless-') as tmp:
        work = Path(tmp)
        os.chmod(work, 0o700)
        runtime_dir = work / 'xdg'
        runtime_dir.mkdir(mode=0o700)
        perf_file = work / 'sdperf.log'

        window_so = args.window_so if (args.window_so and args.window_so.is_file()) else build_window_so(work, args.jni_include)

        src_dir = work / 'src'
        probe_out = work / 'out'
        (src_dir / 'dalvik/system').mkdir(parents=True)
        (src_dir / 'android/os').mkdir(parents=True)
        (src_dir / 'android/opengl').mkdir(parents=True)
        probe_out.mkdir()
        java_files = []
        for rel, content in [
            ('dalvik/system/VMRuntime.java', VM_RUNTIME_JAVA),
            ('dalvik/system/CloseGuard.java', CLOSE_GUARD_JAVA),
            ('android/os/Binder.java', BINDER_SHIM_JAVA),
            ('android/os/Process.java', PROCESS_SHIM_JAVA),
            ('android/os/Handler.java', HANDLER_SHIM_JAVA),
            ('android/os/Message.java', MESSAGE_SHIM_JAVA),
            ('android/os/Build.java', BUILD_SHIM_JAVA),
            ('android/opengl/EGL14.java', EGL14_SHIM_JAVA),
            ('WaylandHeadlessProbe.java', PROBE_JAVA),
        ]:
            target = src_dir / rel
            target.write_text(content, encoding='utf-8')
            java_files.append(str(target))
        subprocess.run([
            str(javac), '-nowarn', '--release', '11',
            '-cp', f'{args.classes}:{args.framework}',
            '-d', str(probe_out),
            *java_files,
        ], check=True)

        full_cp = f'{probe_out}:{args.classes}:{args.framework}'

        socket_name = 'wayland-sdtest'
        env = dict(
            os.environ,
            XDG_RUNTIME_DIR=str(runtime_dir),
            WAYLAND_DISPLAY=socket_name,
            SAILDROID_DIRECT_SHM='1',
            SAILDROID_PERF='1',
            SAILDROID_PERF_FILE=str(perf_file),
        )
        env.pop('SAILDROID_HWUI', None)

        compositor = subprocess.Popen(
            [
                weston,
                '--backend=headless',
                '--renderer=pixman',
                f'--socket={socket_name}',
                '--idle-time=0',
                '--no-config',
                '--width=320',
                '--height=480',
            ],
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            socket_path = runtime_dir / socket_name
            deadline = time.monotonic() + 8.0
            while time.monotonic() < deadline:
                if compositor.poll() is not None:
                    err = compositor.stderr.read() if compositor.stderr else ''
                    raise RuntimeError(f'weston exited early ({compositor.returncode}): {err}')
                if socket_path.exists():
                    break
                time.sleep(0.05)
            else:
                raise TimeoutError('Timed out waiting for headless Weston Wayland socket')

            run = subprocess.run(
                [
                    str(java),
                    '-cp', full_cp,
                    'WaylandHeadlessProbe',
                    str(window_so),
                ],
                env=env,
                capture_output=True,
                text=True,
                timeout=20,
            )
            if run.returncode != 0:
                raise RuntimeError(f'WaylandHeadlessProbe failed:\nSTDOUT:\n{run.stdout}\nSTDERR:\n{run.stderr}')
            assert 'WAYLAND_WESTON_SUBTEST=PASS|' in run.stdout, run.stdout
            assert run.stderr.count('SDCOVER=committed|') == 3, f'Expected 3 SDCOVER commits in stderr:\n{run.stderr}'
            assert 'buffer_slot=0' in run.stderr and 'buffer_slot=1' in run.stderr, (
                f'Expected Cover SHM ping-pong across slots 0 and 1:\n{run.stderr}'
            )
            restored = 'SDCOVER=foreground-backdrop-restored|wayland=shm|cpu_copy=0'
            assert run.stderr.count(restored) == 1, f'Expected a foreground parent replacement:\n{run.stderr}'
            assert run.stderr.rfind('SDCOVER=committed|') < run.stderr.index(restored), run.stderr
            perf_text = perf_file.read_text(encoding='utf-8') if perf_file.is_file() else ''
            assert 'SDPERF=meta|api=5|' in perf_text, f'Missing SDPERF meta line in {perf_text!r}'
        finally:
            if compositor.poll() is None:
                compositor.terminate()
                try:
                    compositor.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    compositor.kill()
                    compositor.wait(timeout=2)

        run_wayland_clipboard_suite(work, runtime_dir, java, full_cp, window_so)
        run_wayland_graveyard_protocol_suite(work, runtime_dir, weston, window_so)
        detail = run.stdout.strip().split('|', 1)[1]
        print(f'WAYLAND_HEADLESS=PASS|{detail}|clipboard=utf8,html,uri,self_offer,900k_bidir,epipe,prefocus|graveyard_wire=ok|startup_backdrop_wire=ok|resume_cover_wire=ok')


if __name__ == '__main__':
    main()
