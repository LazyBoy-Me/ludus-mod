package com.modmenu;

import android.content.ContentValues;
import android.content.Context;
import android.net.Uri;
import android.os.Environment;
import android.os.ParcelFileDescriptor;
import android.provider.MediaStore;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.OutputStream;
import java.io.PrintWriter;
import java.io.StringWriter;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;

/**
 * Logs survive the app dying. Two sinks:
 *  - Download/LudusMod/menu.log (MediaStore, readable without root)
 *  - Android/data/<pkg>/files/modmenu.log (private fallback)
 */
public final class ModLog {

    private static File logFile;
    private static OutputStream mirror;
    private static int fd = -1;

    private ModLog() {}

    public static void install(Context ctx) {
        try {
            File dir = ctx.getExternalFilesDir(null);
            if (dir == null) dir = ctx.getFilesDir();
            if (dir != null && !dir.exists()) dir.mkdirs();
            logFile = new File(dir, "modmenu.log");
        } catch (Throwable ignored) {
        }

        installMirror(ctx);

        final Thread.UncaughtExceptionHandler prev = Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler((t, e) -> {
            write("java crash on " + t.getName(), e);
            if (prev != null) prev.uncaughtException(t, e);
        });

        write("---- menu boot ----");
        if (fd >= 0) {
            try {
                Native.logFd(fd);
            } catch (Throwable t) {
                write("native logFd failed", t);
            }
        }
    }

    private static void installMirror(Context ctx) {
        try {
            Uri collection = MediaStore.Downloads.EXTERNAL_CONTENT_URI;
            String rel = Environment.DIRECTORY_DOWNLOADS + "/LudusMod/";
            try {
                android.database.Cursor c = ctx.getContentResolver().query(collection,
                        new String[]{MediaStore.MediaColumns._ID},
                        MediaStore.MediaColumns.RELATIVE_PATH + "=?",
                        new String[]{rel}, null);
                if (c != null) {
                    while (c.moveToNext()) {
                        long id = c.getLong(0);
                        Uri row = android.content.ContentUris.withAppendedId(collection, id);
                        try {
                            ctx.getContentResolver().delete(row, null, null);
                        } catch (Throwable ignored) {
                        }
                    }
                    c.close();
                }
            } catch (Throwable ignored) {
            }

            ContentValues v = new ContentValues();
            v.put(MediaStore.MediaColumns.DISPLAY_NAME, "menu.log");
            v.put(MediaStore.MediaColumns.MIME_TYPE, "text/plain");
            v.put(MediaStore.MediaColumns.RELATIVE_PATH, rel);
            Uri uri = ctx.getContentResolver().insert(collection, v);
            if (uri == null) return;

            ParcelFileDescriptor pfd = null;
            try {
                pfd = ctx.getContentResolver().openFileDescriptor(uri, "wa");
            } catch (Throwable t) {
                pfd = ctx.getContentResolver().openFileDescriptor(uri, "w");
            }
            if (pfd == null) return;
            fd = pfd.getFd();
            mirror = new ParcelFileDescriptor.AutoCloseOutputStream(pfd);
        } catch (Throwable t) {
            Log.e("modmenu", "mirror log failed", t);
        }
    }

    public static String path() {
        return logFile == null ? "" : logFile.getAbsolutePath();
    }

    public static void write(String line) {
        write(line, null);
    }

    public static synchronized void write(String tag, Throwable e) {
        StringBuilder sb = new StringBuilder(256);
        sb.append("==== ")
          .append(new SimpleDateFormat("yyyy-MM-dd HH:mm:ss.SSS", Locale.US).format(new Date()))
          .append(' ').append(tag).append('\n');
        if (e != null) {
            StringWriter sw = new StringWriter();
            e.printStackTrace(new PrintWriter(sw));
            sb.append(sw).append('\n');
        }

        if (mirror != null) {
            try {
                mirror.write(sb.toString().getBytes("UTF-8"));
                mirror.flush();
            } catch (Throwable ignored) {
            }
        }
        if (e != null) Log.e("modmenu", tag, e);
        else Log.i("modmenu", tag);

        if (mirror != null || logFile == null) return;
        try (FileOutputStream fos = new FileOutputStream(logFile, true)) {
            fos.write(sb.toString().getBytes("UTF-8"));
        } catch (Throwable ignored) {
        }
    }
}
