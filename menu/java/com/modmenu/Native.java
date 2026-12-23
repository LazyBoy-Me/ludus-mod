package com.modmenu;

/**
 * Safe JNI bridge into libmodmenu.so.
 *
 * Every call is wrapped: if the library is missing, the ABI is wrong, or the
 * native side throws, the menu keeps working instead of taking the game down.
 */
public final class Native {

    private static boolean loaded;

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
    private static native int nState();
    private static native String nDiag();
    private static native int nSetCheat(int id, boolean on);
    private static native int nAddResource(int type, int amount);

    /** Starts the worker once. Safe to call any number of times. */
    public static boolean boot() {
        if (!loaded) return false;
        try {
            return nInit();
        } catch (Throwable t) {
            ModLog.write("native init failed", t);
            return false;
        }
    }

    public static void logPath(String path) {
        if (!loaded || path == null || path.isEmpty()) return;
        try { nSetLogPath(path); } catch (Throwable ignored) {}
    }

    /** 0 = waiting for the engine, 1 = api resolved, 2 = game resolved. */
    public static int state() {
        if (!loaded) return -2;
        try { return nState(); } catch (Throwable t) { return -2; }
    }

    public static String diag() {
        if (!loaded) return "lib not loaded";
        try {
            String d = nDiag();
            return d == null ? "" : d;
        } catch (Throwable t) {
            return "diag unavailable";
        }
    }

    public static int setCheat(int id, boolean on) {
        if (!loaded) return -2;
        try {
            return nSetCheat(id, on);
        } catch (Throwable t) {
            ModLog.write("setCheat " + id + " failed", t);
            return -3;
        }
    }

    public static int addResource(int type, int amount) {
        if (!loaded) return -2;
        try {
            return nAddResource(type, amount);
        } catch (Throwable t) {
            ModLog.write("addResource " + type + " failed", t);
            return -3;
        }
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
