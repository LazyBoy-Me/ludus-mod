package com.modmenu;

import android.app.Activity;
import android.view.ViewGroup;
import android.widget.FrameLayout;

/**
 * Owns the overlay view. It is added straight to the window decor and the same
 * instance is moved between activities, so the panel keeps its state
 * (open/closed, position) when a splash screen or an ad activity comes and goes.
 */
public final class ModOverlay {

    private static Activity hostActivity;
    private static ViewGroup hostRoot;
    private static MenuView menu;
    private static MenuView.Prefs prefs;

    private ModOverlay() {}

    public static synchronized void attach(Activity activity) {
        if (activity == null) return;
        try {
            ViewGroup decor = (ViewGroup) activity.getWindow().getDecorView();
            if (activity == hostActivity && decor == hostRoot
                    && menu != null && menu.getParent() == decor) {
                return;
            }

            detach();

            ModLog.write("attach begin " + activity.getClass().getName());
            Native.bindUnityThread(activity);
            if (prefs == null) prefs = new MenuView.Prefs(activity);
            Native.boot();
            ModLog.write("attach prefs view=" + prefs.view() + " open=" + prefs.open()
                    + " log=" + ModLog.path());

            menu = new MenuView(activity, prefs);
            decor.addView(menu, new FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT));

            hostActivity = activity;
            hostRoot = decor;
            ModApp.markAttached();
            ModLog.write("overlay attached to " + activity.getClass().getName());
        } catch (Throwable t) {
            ModLog.write("attach failed", t);
        }
    }

    public static synchronized void detach() {
        try {
            remove(menu);
        } catch (Throwable ignored) {
        }
        menu = null;
        hostRoot = null;
        hostActivity = null;
    }

    private static void remove(android.view.View view) {
        if (view == null) return;
        ViewGroup parent = (ViewGroup) view.getParent();
        if (parent != null) parent.removeView(view);
    }

    public static synchronized void onActivityDestroyed(Activity activity) {
        if (activity == hostActivity) {
            detach();
        }
    }
}
