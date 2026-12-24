package com.modmenu;

import android.app.Activity;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.os.SystemClock;

import java.lang.reflect.Field;
import java.util.concurrent.Callable;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Safe JNI bridge into libmodmenu.so.
 *
 * il2cpp calls must not run while Unity is still starting and game methods
 * must be called from Unity's main thread. When the UnityPlayer exposes its
 * main HandlerThread we post work there; otherwise we fall back to a single
 * dedicated worker thread. Results are always delivered on the Android main
 * looper.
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
    private static volatile Handler unityHandler;
    // Give Unity's engine/il2cpp time to initialize before the first native call.
    private static volatile long unityReadyAt = Long.MAX_VALUE;
    private static volatile boolean maintainStarted;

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

    private static native void nMarkUnityThread();
    private static native boolean nInit();
    private static native void nSetLogPath(String path);
    private static native void nSetLogFd(int fd);
    private static native int nState();
    private static native String nDiag();
    private static native void nMaintain();
    private static native int nSetCheat(int id, boolean on);
    private static native int nAddResource(int type, int amount);

    private static Object readField(Object target, String name) {
        for (Class<?> c = target.getClass(); c != null; c = c.getSuperclass()) {
            try {
                Field f = c.getDeclaredField(name);
                f.setAccessible(true);
                return f.get(target);
            } catch (NoSuchFieldException ignored) {
            } catch (Throwable t) {
                ModLog.write("unity thread: reading " + name + " failed", t);
                return null;
            }
        }
        return null;
    }

    /**
     * Binds to the Looper of Unity's own main thread (UnityPlayer.m_MainThread)
     * so native game calls run on the il2cpp/Unity main thread, exactly like
     * the game's own code. Never touches il2cpp from here.
     */
    public static void bindUnityThread(Activity activity) {
        if (!loaded || unityHandler != null || activity == null) return;
        try {
            Object player = readField(activity, "mUnityPlayer");
            if (player == null) {
                ModLog.write("unity thread: mUnityPlayer not found on " + activity.getClass().getName());
                return;
            }
            Object main = readField(player, "m_MainThread");
            if (main == null) {
                ModLog.write("unity thread: m_MainThread is null");
                return;
            }
            Handler handler = null;
            if (main instanceof HandlerThread) {
                Looper looper = ((HandlerThread) main).getLooper();
                if (looper != null) handler = new Handler(looper);
            }
            if (handler == null) {
                // com.unity3d.player.G0 (the UnityMain Thread) keeps its
                // Handler in the private field "b".
                Object h = readField(main, "b");
                if (h instanceof Handler) handler = (Handler) h;
            }
            if (handler == null) {
                ModLog.write("unity thread: handler not ready on " + main.getClass().getName());
                return;
            }
            unityHandler = handler;
            unityReadyAt = SystemClock.uptimeMillis() + 9000L;
            Looper l = handler.getLooper();
            ModLog.write("unity thread: bound to "
                    + (l == null ? "?" : l.getThread().getName())
                    + " delay=9s");
        } catch (Throwable t) {
            ModLog.write("unity thread bind failed", t);
        }
    }

    public static boolean onUnityThread() { return unityHandler != null; }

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

    private static <T> void submitGame(final String what, final Callable<T> task, final Callback<T> cb) {
        if (!loaded) {
            deliver(cb, null);
            return;
        }
        final Runnable work = () -> {
            T value = null;
            try {
                value = task.call();
            } catch (Throwable t) {
                ModLog.write("native " + what + " failed", t);
            }
            deliver(cb, value);
        };

        Handler h = unityHandler;
        if (h != null) {
            try {
                Runnable onUnity = () -> {
                    try {
                        nMarkUnityThread();
                    } catch (Throwable t) {
                        ModLog.write("native mark thread failed", t);
                    }
                    work.run();
                };
                long delay = unityReadyAt - SystemClock.uptimeMillis();
                boolean posted = delay > 0 ? h.postDelayed(onUnity, delay) : h.post(onUnity);
                if (posted) {
                    if (delay > 0) ModLog.write("native " + what + " queued (engine warmup " + delay + "ms)");
                    return;
                }
            } catch (Throwable t) {
                ModLog.write("unity post " + what + " failed", t);
            }
        }

        // Fallback: background worker (attaches itself to il2cpp). Wait until
        // Unity has had time to initialize before touching il2cpp.
        try {
            WORKER.execute(() -> {
                long wait = 12000L - SystemClock.elapsedRealtime();
                if (wait > 0) {
                    try {
                        Thread.sleep(wait);
                    } catch (InterruptedException ignored) {
                    }
                }
                work.run();
            });
        } catch (Throwable t) {
            ModLog.write("native queue " + what + " failed", t);
            deliver(cb, null);
        }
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

    /** Keeps added resources above their floor across server state syncs. */
    private static void startMaintainer() {
        final Handler h = unityHandler;
        if (!loaded || h == null || maintainStarted) return;
        maintainStarted = true;
        final Runnable task = new Runnable() {
            @Override
            public void run() {
                if (!loaded) { maintainStarted = false; return; }
                try {
                    nMarkUnityThread();
                    nMaintain();
                } catch (Throwable t) {
                    ModLog.write("native maintain failed", t);
                }
                Handler cur = unityHandler;
                if (cur != null && loaded) {
                    if (!cur.postDelayed(this, 400L)) maintainStarted = false;
                } else {
                    maintainStarted = false;
                }
            }
        };
        long delay = unityReadyAt - SystemClock.uptimeMillis();
        boolean posted = delay > 0 ? h.postDelayed(task, delay) : h.post(task);
        if (!posted) maintainStarted = false;
        else ModLog.write("maintainer scheduled delay=" + Math.max(0L, delay) + "ms");
    }

    /** Queues the one-time native init. Safe to call any number of times. */
    public static boolean boot() {
        if (!loaded) return false;
        submitGame("init", () -> Boolean.valueOf(nInit()), null);
        startMaintainer();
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
        submitGame("diag", () -> {
            String d = nDiag();
            return d == null ? "" : d;
        }, cb);
    }

    public static void setCheatAsync(int id, boolean on) {
        if (!loaded) return;
        submitGame("setCheat", () -> Integer.valueOf(nSetCheat(id, on)), null);
    }

    public static void addResourceAsync(int type, int amount, Callback<Integer> cb) {
        if (!loaded) {
            deliver(cb, Integer.valueOf(-2));
            return;
        }
        submitGame("addResource", () -> Integer.valueOf(nAddResource(type, amount)), cb);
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
