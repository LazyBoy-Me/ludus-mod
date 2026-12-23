package com.modmenu;

import android.os.Handler;
import android.os.Looper;

import java.util.concurrent.Callable;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Safe JNI bridge into libmodmenu.so.
 *
 * Every call is wrapped, and every il2cpp call runs on one dedicated worker
 * thread. The Android UI thread must never enter il2cpp: resolving the game
 * while Unity is still starting can block for a long time and freeze/kill the
 * app. Results are delivered back on the main looper.
 */
public final class Native {

    public interface Callback<T> {
        void onResult(T value);
    }

    private static final Handler MAIN = new Handler(Looper.getMainLooper());
    private static final ExecutorService WORKER = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "ludus-native");
        t.setDaemon(true);
        return t;
    });

    private static volatile boolean loaded;

    static {
        try {
            System.loadLibrary("modmenu");
            loaded = true;
        } catch (Throwable t) {
            loaded = false;
            ModLog.write("libmodmenu load failed", t);
        }
    }

    private Native() {}

    public static boolean available() { return loaded; }

    private static native boolean nInit();
    private static native void nSetLogPath(String path);
    private static native void nSetLogFd(int fd);
    private static native int nState();
    private static native String nDiag();
    private static native int nSetCheat(int id, boolean on);
    private static native int nAddResource(int type, int amount);

    private static <T> void deliver(Callback<T> cb, T value) {
        if (cb == null) return;
        MAIN.post(() -> {
            try {
                cb.onResult(value);
            } catch (Throwable t) {
                ModLog.write("native callback failed", t);
            }
        });
    }

    private static <T> void submit(final String what, final Callable<T> task, final Callback<T> cb) {
        if (!loaded) {
            deliver(cb, null);
            return;
        }
        try {
            WORKER.execute(() -> {
                T value = null;
                try {
                    value = task.call();
                } catch (Throwable t) {
                    ModLog.write("native " + what + " failed", t);
                }
                deliver(cb, value);
            });
        } catch (Throwable t) {
            ModLog.write("native queue " + what + " failed", t);
            deliver(cb, null);
        }
    }

    /** Queues the one-time native init. Safe to call any number of times. */
    public static boolean boot() {
        if (!loaded) return false;
        submit("init", () -> Boolean.valueOf(nInit()), null);
        return true;
    }

    public static void logPath(String path) {
        if (!loaded || path == null || path.isEmpty()) return;
        submit("logPath", () -> {
            nSetLogPath(path);
            return null;
        }, null);
    }

    /** Mirror native logs and crash signals into the MediaStore log fd. */
    public static void logFd(int fd) {
        if (!loaded || fd < 0) return;
        try {
            nSetLogFd(fd);
        } catch (Throwable t) {
            ModLog.write("native logFd failed", t);
        }
    }

    /** 0 = waiting for the engine, 1 = api resolved, 2 = game resolved. */
    public static int state() {
        if (!loaded) return -2;
        try { return nState(); } catch (Throwable t) { return -2; }
    }

    public static void diagAsync(Callback<String> cb) {
        if (!loaded) {
            deliver(cb, "lib not loaded");
            return;
        }
        submit("diag", () -> {
            String d = nDiag();
            return d == null ? "" : d;
        }, cb);
    }

    public static void setCheatAsync(int id, boolean on) {
        if (!loaded) return;
        submit("setCheat", () -> Integer.valueOf(nSetCheat(id, on)), null);
    }

    public static void addResourceAsync(int type, int amount, Callback<Integer> cb) {
        if (!loaded) {
            deliver(cb, Integer.valueOf(-2));
            return;
        }
        submit("addResource", () -> Integer.valueOf(nAddResource(type, amount)), cb);
    }

    public static String stateText() {
        switch (state()) {
            case 2: return "native: ready";
            case 1: return "native: waiting for game";
            case 0: return "native: starting";
            case -1: return "native: safe mode";
            default: return "native: not loaded";
        }
    }
}
