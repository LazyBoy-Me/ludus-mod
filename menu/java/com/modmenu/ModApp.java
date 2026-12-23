package com.modmenu;

import android.app.Activity;
import android.app.Application;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;

/**
 * Injected Application. Boots the logger and overlay, then hangs the panel on
 * whatever activity is on screen. Nothing here is allowed to throw: any failure
 * is written to modmenu.log and the game keeps running.
 */
public class ModApp extends Application implements Application.ActivityLifecycleCallbacks {

    private static final Handler MAIN = new Handler(Looper.getMainLooper());
    private static ModApp sInstance;
    private Activity current;

    @Override
    public void onCreate() {
        super.onCreate();
        sInstance = this;
        try {
            ModLog.install(this);
            registerActivityLifecycleCallbacks(this);
            ModLog.write("application created, native=" + Native.stateText());
        } catch (Throwable t) {
            ModLog.write("app init failed", t);
        }
    }

    public static ModApp get() {
        return sInstance;
    }

    private void postAttach(final Activity activity) {
        MAIN.postDelayed(() -> {
            try {
                ModOverlay.attach(activity);
            } catch (Throwable t) {
                ModLog.write("attach failed", t);
            }
        }, 350);
    }

    @Override
    public void onActivityResumed(Activity activity) {
        current = activity;
        postAttach(activity);
    }

    @Override public void onActivityCreated(Activity activity, Bundle b) {}
    @Override public void onActivityStarted(Activity activity) {}
    @Override public void onActivityPaused(Activity activity) {}
    @Override public void onActivityStopped(Activity activity) {}
    @Override public void onActivitySaveInstanceState(Activity activity, Bundle b) {}

    @Override
    public void onActivityDestroyed(Activity activity) {
        if (current == activity) current = null;
        ModOverlay.onActivityDestroyed(activity);
    }
}
