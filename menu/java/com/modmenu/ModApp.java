package com.modmenu;

import android.app.Activity;
import android.app.ActivityManager;
import android.app.Application;
import android.app.ApplicationExitInfo;
import android.content.Context;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;

import java.io.InputStream;
import java.util.List;
import java.util.Map;

/**
 * Boots the logger and overlay lifecycle hooks without replacing the game's
 * own Application class (com.safedk.android.SafeDKApplication). Started from
 * ModProvider, which Android creates after Application.onCreate and before
 * the launcher activity.
 *
 * Nothing in here loads libmodmenu.so eagerly; the native bridge is touched
 * only when the overlay attaches, after Unity has resumed.
 */
public final class ModApp implements Application.ActivityLifecycleCallbacks {

    private static final Handler MAIN = new Handler(Looper.getMainLooper());
    private static ModApp sInstance;
    private static boolean sStarted;
    private static volatile boolean sAttached;

    private Activity current;

    private ModApp() {}

    public static synchronized void start(Context context) {
        if (sStarted) return;
        sStarted = true;
        try {
            Application app = context instanceof Application
                    ? (Application) context
                    : (Application) context.getApplicationContext();
            if (app == null) return;
            sInstance = new ModApp();
            ModLog.install(app);
            app.registerActivityLifecycleCallbacks(sInstance);
            ModLog.write("mod bootstrap started, app=" + app.getClass().getName());
            logPreviousExit(app);
            startWatchdog();
        } catch (Throwable t) {
            ModLog.write("bootstrap failed", t);
        }
    }

    static void markAttached() {
        sAttached = true;
    }

    /** Logs why the previous process died using ApplicationExitInfo (API 30+). */
    private static void logPreviousExit(final Application app) {
        Thread thread = new Thread(() -> {
            try {
                if (Build.VERSION.SDK_INT < 30) return;
                ActivityManager am = (ActivityManager) app.getSystemService(Context.ACTIVITY_SERVICE);
                if (am == null) return;
                List<ApplicationExitInfo> list =
                        am.getHistoricalProcessExitReasons(app.getPackageName(), 0, 8);
                if (list == null || list.isEmpty()) {
                    ModLog.write("exit history: none");
                    return;
                }
                long now = System.currentTimeMillis();
                int shown = 0;
                for (ApplicationExitInfo info : list) {
                    long age = now - info.getTimestamp();
                    if (age < 0 || age > 24L * 3600L * 1000L) continue;
                    if (shown++ >= 3) break;
                    StringBuilder sb = new StringBuilder();
                    sb.append("exit history: ageMs=").append(age)
                            .append(" reason=").append(info.getReason())
                            .append(" status=").append(info.getStatus())
                            .append(" importance=").append(info.getImportance())
                            .append(" pid=").append(info.getPid())
                            .append(" desc=").append(info.getDescription());
                    String trace = readExitTrace(info);
                    if (!trace.isEmpty()) sb.append("\n--- trace ---\n").append(trace);
                    ModLog.write(sb.toString());
                }
                if (shown == 0) ModLog.write("exit history: no recent entries");
            } catch (Throwable t) {
                ModLog.write("exit history failed", t);
            }
        }, "ludus-exitinfo");
        thread.setDaemon(true);
        thread.start();
    }

    private static String readExitTrace(ApplicationExitInfo info) {
        try (InputStream in = info.getTraceInputStream()) {
            if (in == null) return "";
            byte[] buf = new byte[4096];
            StringBuilder sb = new StringBuilder();
            int total = 0;
            int n;
            while (total < 12000 && (n = in.read(buf, 0, Math.min(buf.length, 12000 - total))) > 0) {
                sb.append(new String(buf, 0, n, "UTF-8"));
                total += n;
            }
            return sb.toString().trim();
        } catch (Throwable t) {
            return "(trace unavailable: " + t + ")";
        }
    }

    private static void startWatchdog() {
        Thread t = new Thread(() -> {
            for (int i = 0; i < 2; i++) {
                try {
                    Thread.sleep(i == 0 ? 6000 : 9000);
                } catch (InterruptedException ignored) {
                    return;
                }
                ModLog.write("watchdog " + (i + 1) + " attached=" + sAttached + threads());
            }
        }, "ludus-watchdog");
        t.setDaemon(true);
        t.start();
    }

    private static String threads() {
        StringBuilder sb = new StringBuilder();
        try {
            for (Map.Entry<Thread, StackTraceElement[]> e : Thread.getAllStackTraces().entrySet()) {
                Thread th = e.getKey();
                String name = th.getName();
                if (name == null) continue;
                String low = name.toLowerCase();
                if (!(low.contains("main") || low.contains("unity") || low.contains("render")
                        || low.contains("gfx") || low.contains("gl") || low.contains("signal"))) {
                    continue;
                }
                sb.append('\n').append(name).append(" [").append(th.getState()).append(']');
                StackTraceElement[] st = e.getValue();
                for (int j = 0; j < st.length && j < 14; j++) {
                    sb.append("\n  at ").append(st[j]);
                }
            }
        } catch (Throwable t) {
            sb.append(" stack failed: ").append(t);
        }
        return sb.toString();
    }

    private static String name(Activity activity) {
        return activity == null ? "null" : activity.getClass().getName();
    }

    private static boolean isGameActivity(Activity activity) {
        if (activity == null) return false;
        for (Class<?> c = activity.getClass(); c != null; c = c.getSuperclass()) {
            try {
                c.getDeclaredField("mUnityPlayer");
                return true;
            } catch (NoSuchFieldException ignored) {
            } catch (Throwable ignored) {
                return false;
            }
        }
        return false;
    }

    private void postAttach(final Activity activity) {
        if (!isGameActivity(activity)) {
            ModLog.write("attach skipped non-game activity " + name(activity));
            return;
        }
        MAIN.postDelayed(() -> {
            try {
                ModOverlay.attach(activity);
            } catch (Throwable t) {
                ModLog.write("attach failed", t);
            }
        }, 500);
    }

    @Override
    public void onActivityCreated(Activity activity, Bundle b) {
        ModLog.write("activity created " + name(activity));
    }

    @Override
    public void onActivityStarted(Activity activity) {
        ModLog.write("activity started " + name(activity));
    }

    @Override
    public void onActivityResumed(Activity activity) {
        current = activity;
        ModLog.write("activity resumed " + name(activity));
        postAttach(activity);
    }

    @Override
    public void onActivityPaused(Activity activity) {
        ModLog.write("activity paused " + name(activity));
    }

    @Override
    public void onActivityStopped(Activity activity) {
        ModLog.write("activity stopped " + name(activity));
    }

    @Override
    public void onActivitySaveInstanceState(Activity activity, Bundle b) {}

    @Override
    public void onActivityDestroyed(Activity activity) {
        ModLog.write("activity destroyed " + name(activity));
        if (current == activity) current = null;
        ModOverlay.onActivityDestroyed(activity);
    }
}
