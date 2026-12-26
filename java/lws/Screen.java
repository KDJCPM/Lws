// Copyright (C) 2026 KDJCPM and contributors
// SPDX-License-Identifier: GPL-3.0-or-later
package lws;

import android.content.Context;
import android.graphics.PixelFormat;
import android.os.IBinder;
import android.os.Looper;
import android.os.PowerManager;
import android.view.Surface;
import android.view.SurfaceControl;

/**
 * The Android side of Lws: a fullscreen SurfaceFlinger layer with no app behind
 * it, whose Surface is handed to liblws.so where the compositor runs.
 *
 * The launcher starts this with app_process as uid 1000, after it has bound the
 * Wayland/control sockets, probed input devices and unpacked the payload:
 *
 *   lws.Screen LIB LISTEN_FD CONTROL_FD WIDTH HEIGHT INPUT_COUNT INPUT_FD...
 *
 * LIB is liblws.so, LISTEN_FD and CONTROL_FD are already-open listening sockets
 * (CONTROL_FD is -1 when no control socket was requested), and the remaining
 * arguments are the input fds the launcher grabbed for us. No Activity, no
 * Context and no system_server are needed; SurfaceFlinger drops the layer when
 * this process ends.
 */
public final class Screen {
    // Held in static fields so the garbage collector keeps them alive for as
    // long as we run: a collected Binder takes its linkToDeath() with it, and
    // a collected wake lock stops keeping the panel on.
    private static SurfaceControl layer;
    private static IBinder flinger;
    private static PowerManager.WakeLock awake;

    private static void fail(String message) {
        System.err.println("lws: " + message);
        System.exit(1);
    }

    public static void main(String[] args) {
        if (args == null || args.length < 6) {
            fail("usage: lws.Screen LIB LISTEN_FD CONTROL_FD WIDTH HEIGHT "
                    + "INPUT_COUNT [INPUT_FD...]");
        }
        try {
            final String lib = args[0];
            final int listenFd = Integer.parseInt(args[1]);
            final int controlFd = Integer.parseInt(args[2]);
            final int width = Integer.parseInt(args[3]);
            final int height = Integer.parseInt(args[4]);
            final int inputCount = Integer.parseInt(args[5]);
            if (listenFd < 0 || width < 1 || height < 1 || inputCount < 0
                    || args.length != 6 + inputCount) {
                fail("bad arguments: listen=" + listenFd + " control=" + controlFd
                        + " size=" + width + "x" + height + " inputs=" + inputCount
                        + " args=" + args.length);
            }
            final int[] inputFds = new int[inputCount];
            for (int i = 0; i < inputCount; i++)
                inputFds[i] = Integer.parseInt(args[6 + i]);

            System.load(lib);
            watchSurfaceFlinger();

            // One fullscreen layer on the built-in display, opaque and on top.
            // Hidden API: a layer with no parent has to be put on a display's
            // layer stack; 0 is the built-in one, as Zygone does.
            layer = new SurfaceControl.Builder().setName("lws")
                    .setBufferSize(width, height)
                    .setFormat(PixelFormat.RGBA_8888).setOpaque(true).build();
            SurfaceControl.Transaction t = new SurfaceControl.Transaction();
            SurfaceControl.Transaction.class
                    .getMethod("setLayerStack", SurfaceControl.class, int.class)
                    .invoke(t, layer, 0);
            t.setLayer(layer, Integer.MAX_VALUE - 1)
                    .setVisibility(layer, true).apply();

            stayAwake();

            final Surface surface = new Surface(layer);
            final boolean served =
                    serve(surface, listenFd, controlFd, width, height, inputFds);
            System.exit(served ? 0 : 1);
        } catch (Throwable e) {
            System.err.println("lws: screen helper failed: " + e);
            e.printStackTrace(System.err);
            System.exit(1);
        }
    }

    /**
     * Keeps the panel on while Lws is what is shown, as Zygone does: with no
     * window, Android would otherwise turn the screen off after its timeout.
     * There is no Activity, so a system-context wake lock is made through
     * ActivityThread. The lock lives until this process ends. Entirely
     * optional: a device that refuses it still runs Lws.
     */
    @SuppressWarnings("deprecation") // the replacement is a window flag; we have no window
    private static void stayAwake() {
        try {
            if (awake != null) {
                awake.acquire();
                return;
            }
            Looper.prepareMainLooper();
            Class<?> thread = Class.forName("android.app.ActivityThread");
            Object main = thread.getMethod("systemMain").invoke(null);
            Context context =
                    (Context) thread.getMethod("getSystemContext").invoke(main);
            awake = ((PowerManager) context.getSystemService(Context.POWER_SERVICE))
                    .newWakeLock(PowerManager.SCREEN_BRIGHT_WAKE_LOCK
                            | PowerManager.ACQUIRE_CAUSES_WAKEUP, "lws:screen");
            awake.acquire();
        } catch (ReflectiveOperationException | RuntimeException e) {
            System.err.println("lws: the panel may turn itself off: " + e);
        }
    }

    /**
     * Without this, a SurfaceFlinger that died and came back would find this
     * process still serving and the launcher still holding the touchscreen for
     * it. Halted, not exited: anything waiting on the dead SurfaceFlinger would
     * wait. The launcher's child-death signal cleans up when we are gone.
     */
    private static void watchSurfaceFlinger() {
        try {
            flinger = (IBinder) Class.forName("android.os.ServiceManager")
                    .getMethod("checkService", String.class)
                    .invoke(null, "SurfaceFlinger");
            if (flinger == null)
                throw new IllegalStateException("no SurfaceFlinger service");
            flinger.linkToDeath(() -> {
                System.err.println("lws: SurfaceFlinger is gone");
                Runtime.getRuntime().halt(1);
            }, 0);
        } catch (ReflectiveOperationException | RuntimeException
                | android.os.RemoteException e) {
            // Losing the watchdog is not fatal: the layer still works.
            System.err.println("lws: cannot watch SurfaceFlinger: " + e);
        }
    }

    private static native boolean serve(Surface surface, int listenFd,
            int controlFd, int width, int height, int[] inputFds);
}
