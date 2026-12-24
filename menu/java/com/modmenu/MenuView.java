package com.modmenu;

import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.SystemClock;
import android.text.TextUtils;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewConfiguration;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.util.Locale;

/**
 * LUDUS MOD overlay — the whole menu lives in one view.
 *
 * Three window states, remembered between launches:
 *   FULL    panel open
 *   MINI    only the small handle is visible (panel collapsed)
 *   HIDDEN  a single dot on the edge; tapping it brings the panel back
 */
public class MenuView extends FrameLayout {

    interface Settings {
        boolean cheat(int id);
        void setCheat(int id, boolean on);

        boolean open();
        void setOpen(boolean open);

        int view();
        void setView(int view);

        float pillX();
        float pillY();
        void setPill(float x, float y);
    }

    static class Prefs implements Settings {
        private final SharedPreferences sp;

        Prefs(Context c) {
            sp = c.getSharedPreferences("ludusmod", Context.MODE_PRIVATE);
            // Always boot collapsed: nothing native may run while Unity is
            // still loading. Cheat toggles and handle position are kept.
            sp.edit().putInt("prefs_ver", 3)
                    .putInt("view", VIEW_MINI)
                    .putBoolean("open", false)
                    .apply();
        }

        public boolean cheat(int id) { return sp.getBoolean("cheat" + id, false); }
        public void setCheat(int id, boolean on) {
            sp.edit().putBoolean("cheat" + id, on).apply();
            if (on && Native.boot()) Native.setCheatAsync(id, true);
        }

        public boolean open() { return sp.getBoolean("open", false); }
        public void setOpen(boolean open) { sp.edit().putBoolean("open", open).apply(); }

        public int view() { return sp.getInt("view", VIEW_MINI); }
        public void setView(int v) { sp.edit().putInt("view", v).apply(); }

        public float pillX() { return sp.getFloat("pillx", -1f); }
        public float pillY() { return sp.getFloat("pilly", -1f); }
        public void setPill(float x, float y) { sp.edit().putFloat("pillx", x).putFloat("pilly", y).apply(); }
    }

    // ---- design tokens ------------------------------------------------------
    private static final int C_BG        = 0xEA0F0F23;
    private static final int C_CARD      = 0xFF1E1C35;
    private static final int C_MUTED_BG  = 0xFF27273B;
    private static final int C_PRIMARY   = 0xFF7C3AED;
    private static final int C_BORDER    = 0x804C1D95;
    private static final int C_TEXT      = 0xFFE2E8F0;
    private static final int C_MUTED     = 0xFF94A3B8;
    private static final int C_MINT      = 0xFF34D399;
    private static final int C_ROSE      = 0xFFF43F5E;

    static final int VIEW_FULL = 0;
    static final int VIEW_MINI = 1;
    static final int VIEW_HIDDEN = 2;

    // cheat ids, mirrored in modmenu.cpp
    static final int CHEAT_NO_ADS = 0;
    static final int CHEAT_FREE_UPGRADES = 1;
    static final int CHEAT_PASS = 2;
    static final int CHEAT_UNLIMITED_MATCH_COINS = 3;
    static final int CHEAT_FREE_SPEND = 4;

    // resource types, mirrored in SharedLogic.Definitions.PlayerResources.ResourceType
    static final int RES_GOLD = 1;
    static final int RES_HARD = 2;
    static final int RES_LOTTERY = 3;
    static final int RES_RUNE = 8;
    static final int RES_RUNE_HARD = 9;
    static final int RES_JOKER = 20;

    private final Settings settings;
    private final int panelWidth;
    private final float density;
    private final int slop;

    private final TextView handle;
    private final View dot;
    private final LinearLayout panel;

    private TextView status;
    private boolean appliedOnce = false;
    private boolean diagInFlight = false;
    private long lastDiagAt = 0L;

    private int mode = VIEW_MINI;

    public MenuView(Context c, Settings settings) {
        super(c);
        this.settings = settings;
        density = getResources().getDisplayMetrics().density;
        slop = ViewConfiguration.get(c).getScaledTouchSlop();
        panelWidth = dp(276);

        setClipChildren(false);
        setClipToPadding(false);

        handle = buildHandle(c);
        FrameLayout.LayoutParams hlp = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT);
        hlp.leftMargin = dp(12);
        hlp.topMargin = dp(96);
        addView(handle, hlp);

        dot = buildDot(c);
        FrameLayout.LayoutParams dlp = new FrameLayout.LayoutParams(dp(26), dp(26));
        dlp.leftMargin = dp(12);
        dlp.topMargin = dp(96);
        addView(dot, dlp);
        dot.setVisibility(GONE);

        panel = buildPanel(c);
        FrameLayout.LayoutParams plp = new FrameLayout.LayoutParams(
                panelWidth, FrameLayout.LayoutParams.WRAP_CONTENT);
        plp.leftMargin = dp(12);
        plp.topMargin = dp(150);
        addView(panel, plp);

        restorePosition();
        handle.setOnTouchListener(new DragToMove(handle));
        dot.setOnTouchListener(new DragToMove(dot));

        mode = settings.view();
        if (mode == VIEW_FULL && !settings.open()) mode = VIEW_MINI;
        applyMode(false);
        if (settings.cheat(CHEAT_UNLIMITED_MATCH_COINS) && Native.boot()) {
            Native.setCheatAsync(CHEAT_UNLIMITED_MATCH_COINS, true);
        }
        ModLog.write("menu created mode=" + mode + " open=" + settings.open());

        postDelayed(ticker, 800);
    }

    // ------------------------------------------------------------- handle/dot

    private TextView buildHandle(Context c) {
        TextView t = new TextView(c);
        t.setText("LUDUS");
        t.setTextColor(C_TEXT);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        t.setTypeface(Typeface.create(Typeface.MONOSPACE, Typeface.BOLD));
        t.setLetterSpacing(0.16f);
        t.setGravity(Gravity.CENTER);
        t.setMinHeight(dp(40));
        t.setMinWidth(dp(84));
        t.setPadding(dp(14), dp(9), dp(14), dp(9));

        GradientDrawable bg = new GradientDrawable();
        bg.setColor(0xF015142B);
        bg.setCornerRadius(dp(13));
        bg.setStroke(dp(1), 0x997C3AED);
        t.setBackground(bg);
        t.setElevation(dp(8));
        t.setContentDescription("Ludus menu handle");
        return t;
    }

    private View buildDot(Context c) {
        FrameLayout holder = new FrameLayout(c);
        View v = new View(c);
        GradientDrawable bg = new GradientDrawable();
        bg.setShape(GradientDrawable.OVAL);
        bg.setColor(0xE67C3AED);
        bg.setStroke(dp(1), 0xCCF43F5E);
        v.setBackground(bg);
        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(dp(14), dp(14));
        lp.gravity = Gravity.CENTER;
        holder.addView(v, lp);
        holder.setContentDescription("Show Ludus menu");
        holder.setMinimumWidth(dp(26));
        holder.setMinimumHeight(dp(26));
        return holder;
    }

    // ------------------------------------------------------------------ panel

    private LinearLayout buildPanel(Context c) {
        LinearLayout p = new LinearLayout(c);
        p.setOrientation(LinearLayout.VERTICAL);
        p.setPadding(dp(14), dp(12), dp(14), dp(12));

        GradientDrawable bg = new GradientDrawable();
        bg.setColor(C_BG);
        bg.setCornerRadius(dp(18));
        bg.setStroke(dp(1), C_BORDER);
        p.setBackground(bg);
        p.setElevation(dp(14));
        p.setClickable(true);

        p.addView(buildHeader(c));
        p.addView(divider(c, dp(10)));

        p.addView(section(c, "CHEATS"));
        p.addView(toggleRow(c, "NO ADS", CHEAT_NO_ADS));
        p.addView(toggleRow(c, "FREE UPGRADES", CHEAT_FREE_UPGRADES));
        p.addView(toggleRow(c, "SEASON PASS", CHEAT_PASS));
        p.addView(toggleRow(c, "UNLIMITED MATCH COINS", CHEAT_UNLIMITED_MATCH_COINS));
        p.addView(toggleRow(c, "ZERO-COST SPEND", CHEAT_FREE_SPEND));

        p.addView(divider(c, dp(8)));
        p.addView(section(c, "ADD RESOURCES"));

        addResourceRow(p, c, "GOLD", RES_GOLD, 100000);
        addResourceRow(p, c, "GEMS", RES_HARD, 100000);
        addResourceRow(p, c, "RUNES", RES_RUNE, 50000);
        addResourceRow(p, c, "HARD RUNES", RES_RUNE_HARD, 50000);
        addResourceRow(p, c, "JOKER CARDS", RES_JOKER, 1000);
        addResourceRow(p, c, "LOTTERY", RES_LOTTERY, 1000);

        p.addView(divider(c, dp(10)));

        status = text(c, Native.stateText(), 8, C_MUTED, Typeface.NORMAL);
        status.setSingleLine(true);
        status.setEllipsize(TextUtils.TruncateAt.END);
        status.setAlpha(0.85f);
        p.addView(status);

        TextView credit = text(c, "FOR DOTBHAI", 8, 0x66A78BFA, Typeface.BOLD);
        credit.setLetterSpacing(0.30f);
        credit.setGravity(Gravity.END);
        credit.setPadding(0, dp(6), 0, 0);
        p.addView(credit);
        return p;
    }

    private View toggleRow(Context c, String label, int cheatId) {
        Toggle t = new Toggle(c, settings.cheat(cheatId), on -> {
            settings.setCheat(cheatId, on);
            refreshStatus();
        });
        return row(c, label, t);
    }

    private void addResourceRow(LinearLayout parent, Context c, final String label, final int type, final int amount) {
        String gift = "+" + formatAmount(amount);
        TextView button = new TextView(c);
        button.setText(gift);
        button.setTextColor(0xFF04140E);
        button.setTextSize(TypedValue.COMPLEX_UNIT_SP, 10);
        button.setTypeface(Typeface.create(Typeface.MONOSPACE, Typeface.BOLD));
        button.setGravity(Gravity.CENTER);
        button.setPadding(dp(10), dp(5), dp(10), dp(5));
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(dp(9));
        bg.setColor(C_MINT);
        button.setBackground(bg);
        button.setClickable(true);
        button.setFocusable(true);
        button.setOnClickListener(v -> {
            ModLog.write("add " + label + " +" + amount + " requested");
            refreshStatus("+" + formatAmount(amount) + " " + label + " ...");
            Native.addResourceAsync(type, amount, res -> {
                ModLog.write("add " + label + " +" + amount + " -> " + res);
                refreshStatus("+" + formatAmount(amount) + " " + label + " -> " + res);
            });
        });
        parent.addView(row(c, label, button));
    }

    private static String formatAmount(int amount) {
        if (amount >= 1000000) return String.format(Locale.US, "%dM", amount / 1000000);
        if (amount >= 1000) return String.format(Locale.US, "%dK", amount / 1000);
        return String.valueOf(amount);
    }

    private View buildHeader(Context c) {
        LinearLayout top = new LinearLayout(c);
        top.setOrientation(LinearLayout.HORIZONTAL);
        top.setGravity(Gravity.CENTER_VERTICAL);

        LinearLayout titles = new LinearLayout(c);
        titles.setOrientation(LinearLayout.VERTICAL);
        TextView title = text(c, "LUDUS MOD", 15, C_TEXT, Typeface.BOLD);
        title.setTypeface(Typeface.create(Typeface.MONOSPACE, Typeface.BOLD));
        title.setLetterSpacing(0.14f);
        TextView sub = text(c, "v1.39.5", 8, 0xFFA78BFA, Typeface.NORMAL);
        sub.setLetterSpacing(0.22f);
        titles.addView(title);
        titles.addView(sub);
        top.addView(titles, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));

        top.addView(windowButton(c, "\u2013", "Minimize menu", v -> setMode(VIEW_MINI)));
        top.addView(windowButton(c, "\u00d7", "Hide menu", v -> setMode(VIEW_HIDDEN)));
        return top;
    }

    private View windowButton(Context c, String glyph, String desc, View.OnClickListener l) {
        TextView b = new TextView(c);
        b.setText(glyph);
        b.setTextColor(C_TEXT);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setGravity(Gravity.CENTER);
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(dp(10));
        bg.setColor(C_CARD);
        bg.setStroke(dp(1), 0x66F43F5E);
        b.setBackground(bg);
        b.setContentDescription(desc);
        b.setClickable(true);
        b.setFocusable(true);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(dp(36), dp(36));
        lp.leftMargin = dp(6);
        b.setLayoutParams(lp);
        b.setOnClickListener(l);
        return b;
    }

    private View row(Context c, String name, View control) {
        LinearLayout r = new LinearLayout(c);
        r.setOrientation(LinearLayout.HORIZONTAL);
        r.setGravity(Gravity.CENTER_VERTICAL);
        r.setMinimumHeight(dp(40));
        TextView t = text(c, name, 11, C_TEXT, Typeface.NORMAL);
        t.setLetterSpacing(0.06f);
        r.addView(t, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
        r.addView(control);
        return r;
    }

    private TextView section(Context c, String s) {
        TextView t = text(c, s, 9, 0xFFA78BFA, Typeface.BOLD);
        t.setLetterSpacing(0.24f);
        t.setPadding(0, dp(10), 0, dp(2));
        return t;
    }

    private View divider(Context c, int top) {
        View v = new View(c);
        v.setBackgroundColor(0x33A78BFA);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, Math.max(1, dp(0.7f)));
        lp.topMargin = top;
        v.setLayoutParams(lp);
        return v;
    }

    private TextView text(Context c, String s, float size, int color, int style) {
        TextView t = new TextView(c);
        t.setText(s);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, size);
        t.setTextColor(color);
        t.setTypeface(Typeface.MONOSPACE, style);
        return t;
    }

    // ------------------------------------------------------------------ state

    private void applyMode() {
        applyMode(true);
    }

    private void applyMode(boolean allowNative) {
        boolean full = mode == VIEW_FULL;
        panel.setVisibility(full ? VISIBLE : GONE);
        handle.setVisibility(mode == VIEW_HIDDEN ? GONE : VISIBLE);
        dot.setVisibility(mode == VIEW_HIDDEN ? VISIBLE : GONE);

        handle.setText(full ? "LUDUS  \u25be" : "LUDUS");
        handle.setPadding(dp(14), dp(9), dp(14), dp(9));

        if (full) {
            settings.setOpen(true);
            placePanel();
            panel.post(this::placePanel);
            if (allowNative) {
                reapplyCheats();
                refreshStatus();
            }
        }
    }

    private void setMode(int next) {
        mode = next;
        settings.setView(next);
        if (next != VIEW_FULL) settings.setOpen(false);
        applyMode(true);
    }

    private void reapplyCheats() {
        boolean gameReady = Native.state() == 2;
        for (int id = 0; id <= CHEAT_FREE_SPEND; id++) {
            if (!settings.cheat(id)) continue;
            // Match coins patches static il2cpp getters and works before the
            // shared controller is resolved; the rest still wait for state 2.
            if (id == CHEAT_UNLIMITED_MATCH_COINS || gameReady) {
                Native.setCheatAsync(id, true);
            }
        }
        appliedOnce = true;
    }

    private void refreshStatus() {
        refreshStatus("");
    }

    private void refreshStatus(final String prefix) {
        if (status == null) return;
        if (diagInFlight) {
            String line = Native.stateText();
            if (prefix != null && !prefix.isEmpty()) line = prefix + "  |  " + line;
            status.setText(line);
            return;
        }
        diagInFlight = true;
        lastDiagAt = SystemClock.uptimeMillis();
        ModLog.write("diag requested");
        Native.diagAsync(diag -> {
            diagInFlight = false;
            ModLog.write("diag done: " + diag);
            if (status == null) return;
            String d = diag == null ? "" : diag;
            String line = Native.stateText() + (d.isEmpty() ? "" : "  " + d);
            if (prefix != null && !prefix.isEmpty()) line = prefix + "  |  " + line;
            status.setText(line);
        });
    }

    private final Runnable ticker = new Runnable() {
        @Override
        public void run() {
            try {
                if (Native.state() == 2 && !appliedOnce) reapplyCheats();
                if (mode == VIEW_FULL && !diagInFlight
                        && SystemClock.uptimeMillis() - lastDiagAt > 2500) {
                    refreshStatus();
                }
            } catch (Throwable ignored) {
            }
            postDelayed(this, 1000);
        }
    };

    @Override
    protected void onSizeChanged(int w, int h, int ow, int oh) {
        super.onSizeChanged(w, h, ow, oh);
        clamp(handle);
        clamp(dot);
        placePanel();
    }

    private int dp(float v) {
        return Math.round(v * density);
    }

    // ------------------------------------------------------------ positioning

    private void restorePosition() {
        float x = settings.pillX();
        float y = settings.pillY();
        if (x >= 0 && y >= 0) {
            handle.setX(x);
            handle.setY(y);
            dot.setX(x);
            dot.setY(y);
        }
    }

    private void clamp(View v) {
        if (getWidth() <= 0 || getHeight() <= 0) return;
        float x = Math.max(0, Math.min(v.getX(), getWidth() - v.getWidth()));
        float y = Math.max(0, Math.min(v.getY(), getHeight() - v.getHeight()));
        v.setX(x);
        v.setY(y);
    }

    private void placePanel() {
        if (panel == null || getWidth() <= 0) return;
        FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) panel.getLayoutParams();
        if (lp == null) lp = new FrameLayout.LayoutParams(panelWidth, FrameLayout.LayoutParams.WRAP_CONTENT);

        View anchor = mode == VIEW_HIDDEN ? dot : handle;

        int maxLeft = Math.max(0, getWidth() - panelWidth - dp(4));
        int left = Math.round(anchor.getX());
        if (left > maxLeft) left = maxLeft;
        if (left < dp(4)) left = dp(4);

        int ph = panel.getHeight() > 0 ? panel.getHeight() : dp(360);
        int below = Math.round(anchor.getY() + anchor.getHeight() + dp(6));
        int top = below;
        if (top + ph > getHeight() - dp(4)) {
            int above = Math.round(anchor.getY() - ph - dp(6));
            top = above >= 0 ? above : Math.max(0, getHeight() - ph - dp(4));
        }

        lp.leftMargin = left;
        lp.topMargin = top;
        panel.setLayoutParams(lp);
    }

    private class DragToMove implements OnTouchListener {
        private final View target;
        private float downRawX, downRawY, startX, startY;
        private boolean moved;

        DragToMove(View target) { this.target = target; }

        @Override
        public boolean onTouch(View v, MotionEvent e) {
            switch (e.getActionMasked()) {
                case MotionEvent.ACTION_DOWN:
                    downRawX = e.getRawX();
                    downRawY = e.getRawY();
                    startX = target.getX();
                    startY = target.getY();
                    moved = false;
                    return true;
                case MotionEvent.ACTION_MOVE: {
                    float dx = e.getRawX() - downRawX;
                    float dy = e.getRawY() - downRawY;
                    if (!moved && (Math.abs(dx) > slop || Math.abs(dy) > slop)) moved = true;
                    if (moved) {
                        float nx = startX + dx;
                        float ny = startY + dy;
                        if (getWidth() > 0) nx = Math.max(0, Math.min(nx, getWidth() - target.getWidth()));
                        if (getHeight() > 0) ny = Math.max(0, Math.min(ny, getHeight() - target.getHeight()));
                        target.setX(nx);
                        target.setY(ny);
                        if (mode == VIEW_FULL) placePanel();
                    }
                    return true;
                }
                case MotionEvent.ACTION_UP:
                    if (!moved) {
                        setMode(mode == VIEW_FULL ? VIEW_MINI : VIEW_FULL);
                    } else {
                        handle.setX(target.getX());
                        handle.setY(target.getY());
                        dot.setX(target.getX());
                        dot.setY(target.getY());
                        settings.setPill(target.getX(), target.getY());
                    }
                    return true;
                case MotionEvent.ACTION_CANCEL:
                    return true;
            }
            return false;
        }
    }

    // --------------------------------------------------------------- controls

    interface OnToggle { void onToggle(boolean on); }

    private class Toggle extends FrameLayout {
        private final View track;
        private final View knob;
        private final OnToggle listener;
        private boolean checked;

        Toggle(Context c, boolean initial, OnToggle l) {
            super(c);
            listener = l;
            checked = initial;

            setMinimumWidth(dp(46));
            setMinimumHeight(dp(40));
            setClickable(true);
            setFocusable(true);

            track = new View(c);
            FrameLayout.LayoutParams tlp = new FrameLayout.LayoutParams(dp(46), dp(26));
            tlp.gravity = Gravity.CENTER;
            addView(track, tlp);

            knob = new View(c);
            GradientDrawable kd = new GradientDrawable();
            kd.setShape(GradientDrawable.OVAL);
            kd.setColor(0xFFFFFFFF);
            knob.setBackground(kd);
            FrameLayout.LayoutParams klp = new FrameLayout.LayoutParams(dp(18), dp(18));
            klp.gravity = Gravity.CENTER_VERTICAL;
            addView(knob, klp);

            setOnClickListener(v -> {
                checked = !checked;
                listener.onToggle(checked);
                render(true);
            });
            render(false);
        }

        private void render(boolean animate) {
            GradientDrawable bg = new GradientDrawable();
            bg.setCornerRadius(dp(13));
            bg.setColor(checked ? C_MINT : C_MUTED_BG);
            bg.setStroke(dp(1), checked ? 0x00000000 : 0x55A78BFA);
            track.setBackground(bg);

            float to = checked ? dp(46 - 18 - 4) : dp(4);
            knob.animate().cancel();
            if (animate) {
                knob.animate().translationX(to).setDuration(150).start();
            } else {
                knob.setTranslationX(to);
            }
            setContentDescription(checked ? "on" : "off");
        }
    }
}
