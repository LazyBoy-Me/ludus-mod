package com.modmenu;

import android.app.Activity;
import android.app.Application;
import android.content.Context;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;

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
            startWatchdog();
        } catch (Throwable t) {
            ModLog.write("bootstrap failed", t);
        }
    }

    static void markAttached() {
        sAttached = true;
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

    private void postAttach(final Activity activity) {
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
