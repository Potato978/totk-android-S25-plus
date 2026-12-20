package com.aure.totk;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.graphics.Typeface;
import android.os.IBinder;
import android.graphics.drawable.GradientDrawable;
import android.util.Log;
import android.view.Display;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.TextView;
import android.widget.Toast;

import com.aure.totk.setup.StorageLocation;

import java.io.File;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.LinkedHashMap;
import java.util.Map;

/**
 * Live in-game Stereoscopic Side-by-Side (SBS) 3D overlay & settings dialog for XR glasses
 * (XREAL Air 2 / XREAL One). Supports:
 *   - Modes: Off / Half-SBS / Full-SBS (3840x1080) / Auto
 *   - 3D Engines: Depth Reproj / Dual-Cam AFR / Dual-Pass (Same-Tick True 3D)
 *   - Live Optimization Toggles: Foveation (edge optimization) & Far-2D Cutoff (Unreal-style horizon)
 *   - Live Depth/IPD & Convergence sliders
 */
final class Sbs3dOverlay {
    static final int MODE_OFF  = 0;
    static final int MODE_HALF = 1;
    static final int MODE_FULL = 2;
    static final int MODE_AUTO = 3;

    static final int ENGINE_DEPTH    = 0;
    static final int ENGINE_DUALCAM  = 1;
    static final int ENGINE_DUALPASS = 2;

    static final int FOV_SHIFT   = 0;
    static final int FOV_MASK    = 0x07;
    static final int FAR2D_SHIFT = 3;
    static final int FAR2D_MASK  = 0x38;
    static final int DPOPT_SHIFT = 6;
    static final int DPOPT_MASK  = 0xC0;
    static final int FLAGS_VALID = 0xFF;

    private static final String PREFS = "totk_sbs3d_prefs";
    private static final String[] MODE_LABELS   = {"Off", "Half-SBS", "Full-SBS", "Auto"};
    private static final String[] MODE_ENV      = {"", "half", "full", "auto"};
    private static final String[] ENGINE_LABELS = {"Depth Reproj", "Dual-Cam AFR", "Dual-Pass"};
    private static final String[] ENGINE_ENV    = {"", "dualcam", "dualpass"};
    private static final String[] FOV_LABELS    = {"Off", "Low", "Med (Quest)", "High", "Ultra"};
    private static final String[] FAR2D_LABELS  = {"Off", "Sky >150m", "Far >75m", "Mid >35m", "Near >18m"};
    private static final String[] DEPTH_OPT_LABELS = {"Balanced (32-step)", "Ultra (48-step + Fill)", "Fast (16-step)"};
    private static final String[] AFR_OPT_LABELS   = {"ATW + 30Hz Shadows", "ATW Only (60Hz)", "Off (Raw AFR)"};
    private static final String[] DPOPT_LABELS     = {"Full (Shadow+UI)", "UI-Once", "Off (Double)"};

    private final Activity activity;
    private final XrDisplayBridge xrBridge;
    private final float dp;
    private final WindowManager wm;
    private TextView pillButton;
    private WindowManager.LayoutParams pillParams;
    private boolean pillAttached;
    private boolean destroyed;
    private AlertDialog dialog;

    private int mode = MODE_OFF;
    private int engine = ENGINE_DEPTH;
    private int flags = 0;
    private int vrsTexelSize = 0;
    private int lastActiveMode = MODE_HALF;
    private float depthPct = 40f;
    private float convPct = 35f;
    private boolean autoSwitchedForXr;
    private int savedPhoneMode = MODE_OFF;
    private Runnable dialogRefreshHook;

    Sbs3dOverlay(Activity activity, XrDisplayBridge xrBridge) {
        this.activity = activity;
        this.xrBridge = xrBridge;
        this.wm = activity.getWindowManager();
        this.dp = activity.getResources().getDisplayMetrics().density;
        loadInitialState();
        attachPillButton();
        applyLive(false);
    }

    private int px(float v) { return Math.round(v * dp); }

    private void loadInitialState() {
        // 1. Read live native state (already initialized from totk.env on startup)
        float[] nativeVals = new float[]{0f, 40f, 35f, 0f, 0f, 0f};
        try {
            TotkActivity.nativeGetSbs3d(nativeVals);
            mode = Math.max(MODE_OFF, Math.min(MODE_AUTO, Math.round(nativeVals[0])));
            depthPct = clamp(nativeVals[1], 0f, 100f);
            convPct = clamp(nativeVals[2], 0f, 100f);
            engine = Math.max(ENGINE_DEPTH, Math.min(ENGINE_DUALPASS, Math.round(nativeVals[3])));
            flags = Math.round(nativeVals[4]) & FLAGS_VALID;
            vrsTexelSize = Math.round(nativeVals[5]);
        } catch (Throwable ignored) {}

        if (mode != MODE_OFF) lastActiveMode = mode;
        // 2. Only fall back to SharedPreferences if gameDir/totk.env is unavailable
        SharedPreferences sp = activity.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        if (sp.contains("lastActiveMode")) {
            int savedLast = sp.getInt("lastActiveMode", MODE_HALF);
            if (savedLast >= MODE_HALF && savedLast <= MODE_AUTO) lastActiveMode = savedLast;
        }
        File gameDir = StorageLocation.gameDir(activity);
        if ((gameDir == null || !new File(gameDir, "totk.env").isFile()) && mode == MODE_OFF && sp.contains("mode")) {
            mode = Math.max(MODE_OFF, Math.min(MODE_AUTO, sp.getInt("mode", MODE_OFF)));
            depthPct = clamp(sp.getFloat("depth", 40f), 0f, 100f);
            convPct = clamp(sp.getFloat("conv", 35f), 0f, 100f);
            engine = Math.max(ENGINE_DEPTH, Math.min(ENGINE_DUALPASS, sp.getInt("engine", ENGINE_DEPTH)));
            flags = sp.getInt("flags", 0) & FLAGS_VALID;
            if (mode != MODE_OFF) lastActiveMode = mode;
        }
    }

    private void attachPillButton() {
        View decor = activity.getWindow() != null ? activity.getWindow().getDecorView() : null;
        if (decor == null || wm == null) return;

        pillButton = new TextView(activity);
        pillButton.setText("3D");
        pillButton.setTextSize(12f);
        pillButton.setTypeface(Typeface.DEFAULT_BOLD);
        pillButton.setGravity(Gravity.CENTER);
        pillButton.setPadding(px(12), px(6), px(12), px(6));
        pillButton.setFocusable(false);
        pillButton.setFocusableInTouchMode(false);
        pillButton.setOnClickListener(v -> showDialog());
        pillButton.setOnLongClickListener(v -> {
            mode = (mode == MODE_OFF) ? lastActiveMode : MODE_OFF;
            applyLive(true);
            Toast.makeText(activity, "3D Mode: " + MODE_LABELS[mode], Toast.LENGTH_SHORT).show();
            return true;
        });
        updatePillStyle();

        pillParams = new WindowManager.LayoutParams(
                WindowManager.LayoutParams.WRAP_CONTENT,
                WindowManager.LayoutParams.WRAP_CONTENT,
                WindowManager.LayoutParams.TYPE_APPLICATION_PANEL,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN,
                PixelFormat.TRANSLUCENT);
        pillParams.gravity = Gravity.TOP | Gravity.END;
        pillParams.x = px(28);
        pillParams.y = px(18);

        Runnable tryAttach = new Runnable() {
            int attempts = 0;
            @Override public void run() {
                if (destroyed || pillAttached || activity.isFinishing() || activity.isDestroyed()) return;
                IBinder token = decor.getWindowToken();
                if (token == null) {
                    if (++attempts < 40) decor.postDelayed(this, 100);
                    return;
                }
                pillParams.token = token;
                try {
                    wm.addView(pillButton, pillParams);
                    pillAttached = true;
                } catch (Throwable t) {
                    Log.w("TotkSbs3d", "Failed to attach floating 3D pill", t);
                }
            }
        };
        decor.post(tryAttach);
    }

    void destroy() {
        destroyed = true;
        if (dialog != null && dialog.isShowing()) {
            try { dialog.dismiss(); } catch (Throwable ignored) {}
        }
        dialog = null;
        if (pillAttached && pillButton != null && wm != null) {
            try { wm.removeViewImmediate(pillButton); } catch (Throwable ignored) {}
            pillAttached = false;
        }
    }

    private void updatePillStyle() {
        if (pillButton == null) return;
        boolean on = mode != MODE_OFF;
        boolean xr = xrBridge != null && xrBridge.isAttached();
        String lbl;
        int fill = 0xCC00838F, stroke = 0xFF26C6DA;
        if (!on) {
            lbl = "3D";
            fill = 0x66141B24;
            stroke = 0x55FFFFFF;
        } else if (engine == ENGINE_DUALPASS) {
            lbl = "3D 2X";
            fill = 0xCC6A1B9A;
            stroke = 0xFFCE93D8;
        } else if (engine == ENGINE_DUALCAM) {
            lbl = "3D AFR";
            fill = 0xCC1565C0;
            stroke = 0xFF64B5F6;
        } else {
            lbl = (mode == MODE_FULL) ? "3D FULL" : (mode == MODE_AUTO ? "3D AUTO" : "3D SBS");
        }
        pillButton.setText(xr ? ("XR " + lbl) : lbl);
        pillButton.setTextColor(on ? Color.WHITE : 0xCCFFFFFF);
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(px(12));
        bg.setColor(fill);
        bg.setStroke(px(1), stroke);
        pillButton.setBackground(bg);
        pillButton.setAlpha(on ? 0.85f : 0.45f);
    }

    void toggleDialog() {
        if (dialog != null && dialog.isShowing()) {
            dialog.dismiss();
        } else {
            showDialog();
        }
    }

    void onDisplayChanged() {
        applyDisplayMode();
        updatePillStyle();
        if (dialog != null && dialog.isShowing() && dialogRefreshHook != null) {
            dialogRefreshHook.run();
        }
    }

    void onXrAttachChanged(boolean attached, int w, int h, boolean isXrealAir) {
        if (xrBridge == null || !xrBridge.isAutoMode()) return;
        if (attached) {
            if (!autoSwitchedForXr) {
                savedPhoneMode = mode;
                autoSwitchedForXr = true;
            }
            int target = (w >= 3800 || isXrealAir) ? MODE_FULL : MODE_HALF;
            if (mode != target) {
                mode = target;
                lastActiveMode = target;
                applyLive(false);
                Toast.makeText(activity,
                        "XR Glasses: Auto " + MODE_LABELS[mode] + (w >= 3800 ? " (3840x1080)" : ""),
                        Toast.LENGTH_SHORT).show();
            }
        } else if (autoSwitchedForXr) {
            autoSwitchedForXr = false;
            if (mode != savedPhoneMode) {
                mode = savedPhoneMode;
                applyLive(false);
                Toast.makeText(activity, "XR Unplugged: Restored " + MODE_LABELS[mode], Toast.LENGTH_SHORT).show();
            }
        }
        if (dialog != null && dialog.isShowing() && dialogRefreshHook != null) {
            dialogRefreshHook.run();
        }
    }

    void showDialog() {
        if (activity.isFinishing() || activity.isDestroyed()) return;
        if (dialog != null && dialog.isShowing()) return;

        LinearLayout root = new LinearLayout(activity);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(px(18), px(16), px(18), px(12));
        root.setBackgroundColor(0xFF10161E);

        TextView title = new TextView(activity);
        title.setText("Stereoscopic 3D (SBS) — XR Glasses");
        title.setTextColor(0xFFE8F4FA);
        title.setTextSize(17f);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        root.addView(title);

        TextView dispStatus = new TextView(activity);
        dispStatus.setText(describeDisplay());
        dispStatus.setTextColor(0xFF81D4FA);
        dispStatus.setTextSize(12f);
        dispStatus.setPadding(0, px(4), 0, px(12));
        root.addView(dispStatus);

        // Direct XR Glasses Output + Auto-SBS (bypasses Samsung DeX, no Shizuku)
        final Runnable[] refreshXrRef = new Runnable[1];
        if (xrBridge != null) {
            TextView autoBtn = new TextView(activity);
            autoBtn.setTextSize(12.5f);
            autoBtn.setTypeface(Typeface.DEFAULT_BOLD);
            autoBtn.setGravity(Gravity.CENTER);
            autoBtn.setPadding(px(10), px(9), px(10), px(9));
            autoBtn.setFocusable(true);
            autoBtn.setClickable(true);

            TextView xrBtn = new TextView(activity);
            xrBtn.setTextSize(13f);
            xrBtn.setTypeface(Typeface.DEFAULT_BOLD);
            xrBtn.setGravity(Gravity.CENTER);
            xrBtn.setPadding(px(10), px(10), px(10), px(10));
            xrBtn.setFocusable(true);
            xrBtn.setClickable(true);

            Runnable refreshXr = () -> {
                boolean autoOn = xrBridge.isAutoMode();
                autoBtn.setText(autoOn
                        ? "Auto XR Full-SBS on Plug-In: ON (XREAL Air 2)"
                        : "Auto XR Full-SBS on Plug-In: OFF");
                autoBtn.setTextColor(autoOn ? Color.WHITE : 0xFFB0BEC5);
                GradientDrawable abg = new GradientDrawable();
                abg.setCornerRadius(px(8));
                abg.setColor(autoOn ? 0xFF00695C : 0xFF1B2430);
                abg.setStroke(px(1), autoOn ? 0xFF4DB6AC : 0xFF37474F);
                autoBtn.setBackground(abg);

                boolean active = xrBridge.isEnabled();
                boolean hasExt = xrBridge.findExternalDisplay() != null;
                xrBtn.setText(active
                        ? (xrBridge.isAttached() ? "Direct XR Output: ON (Tap to Return to Phone)" : "Direct XR Output: Waiting for Glasses...")
                        : (hasExt ? "Send Directly to XR Glasses (No DeX)" : "Direct XR Output (Turn DeX OFF & Plug In)"));
                xrBtn.setTextColor(active ? Color.WHITE : 0xFFE0F7FA);
                GradientDrawable bg = new GradientDrawable();
                bg.setCornerRadius(px(8));
                bg.setColor(active ? 0xFF2E7D32 : 0xFF1B2430);
                bg.setStroke(px(1), active ? 0xFF66BB6A : (hasExt ? 0xFF4DD0E1 : 0xFF37474F));
                xrBtn.setBackground(bg);
                dispStatus.setText(describeDisplay());
            };
            refreshXrRef[0] = refreshXr;
            autoBtn.setOnClickListener(v -> {
                xrBridge.setAutoMode(!xrBridge.isAutoMode());
                refreshXr.run();
            });
            xrBtn.setOnClickListener(v -> {
                if (xrBridge.isEnabled() && !xrBridge.isAttached()) {
                    xrBridge.refresh();
                } else {
                    xrBridge.setEnabled(!xrBridge.isEnabled());
                }
                refreshXr.run();
            });
            refreshXr.run();
            LinearLayout.LayoutParams alp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            alp.bottomMargin = px(8);
            root.addView(autoBtn, alp);

            LinearLayout.LayoutParams xlp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            xlp.bottomMargin = px(12);
            root.addView(xrBtn, xlp);
        }

        // Mode row (Off / Half-SBS / Full-SBS / Auto)
        TextView modeHdr = new TextView(activity);
        modeHdr.setText("3D Mode (L3 + R3 shortcut)");
        modeHdr.setTextColor(0xFFB0BEC5);
        modeHdr.setTextSize(12f);
        modeHdr.setPadding(0, 0, 0, px(6));
        root.addView(modeHdr);

        LinearLayout modeRow = new LinearLayout(activity);
        modeRow.setOrientation(LinearLayout.HORIZONTAL);
        TextView[] modeBtns = new TextView[MODE_LABELS.length];

        // 3D Engine row (Depth Reproj / Dual-Cam AFR / Dual-Pass)
        TextView engHdr = new TextView(activity);
        engHdr.setText("3D Engine (Live Switch)");
        engHdr.setTextColor(0xFFB0BEC5);
        engHdr.setTextSize(12f);
        engHdr.setPadding(0, px(12), 0, px(6));

        LinearLayout engRow = new LinearLayout(activity);
        engRow.setOrientation(LinearLayout.HORIZONTAL);
        TextView[] engBtns = new TextView[ENGINE_LABELS.length];

        TextView engHint = new TextView(activity);
        engHint.setTextColor(0xFF90A4AE);
        engHint.setTextSize(11f);
        engHint.setPadding(0, px(5), 0, 0);

        // Live Optimization controls (Hardware VRS Foveation + Far-2D Cutoff + Dual-Pass Oculus Opts)
        TextView optHdr = new TextView(activity);
        optHdr.setText("3D Performance & Comfort (Tap to Cycle)");
        optHdr.setTextColor(0xFFB0BEC5);
        optHdr.setTextSize(12f);
        optHdr.setPadding(0, px(12), 0, px(6));

        LinearLayout optRow = new LinearLayout(activity);
        optRow.setOrientation(LinearLayout.HORIZONTAL);
        TextView fovBtn = new TextView(activity);
        TextView farBtn = new TextView(activity);
        TextView dpOptBtn = new TextView(activity);
        TextView optHint = new TextView(activity);
        optHint.setTextColor(0xFF90A4AE);
        optHint.setTextSize(11f);
        optHint.setPadding(0, px(5), 0, 0);
        for (TextView b : new TextView[]{fovBtn, farBtn, dpOptBtn}) {
            b.setTextSize(12f);
            b.setTypeface(Typeface.DEFAULT_BOLD);
            b.setGravity(Gravity.CENTER);
            b.setPadding(px(8), px(9), px(8), px(9));
            b.setFocusable(true);
            b.setClickable(true);
        }

        Runnable refreshModes = () -> {
            for (int i = 0; i < modeBtns.length; i++) {
                boolean sel = (i == mode);
                modeBtns[i].setTextColor(sel ? Color.WHITE : 0xFFB0BEC5);
                GradientDrawable bg = new GradientDrawable();
                bg.setCornerRadius(px(8));
                bg.setColor(sel ? 0xFF00838F : 0xFF1B2430);
                bg.setStroke(px(1), sel ? 0xFF4DD0E1 : 0xFF2E3B4E);
                modeBtns[i].setBackground(bg);
            }
            for (int i = 0; i < engBtns.length; i++) {
                boolean sel = (i == engine);
                int selFill = (i == ENGINE_DUALPASS) ? 0xFF6A1B9A : (i == ENGINE_DUALCAM ? 0xFF1565C0 : 0xFF00838F);
                int selStroke = (i == ENGINE_DUALPASS) ? 0xFFCE93D8 : (i == ENGINE_DUALCAM ? 0xFF64B5F6 : 0xFF4DD0E1);
                engBtns[i].setTextColor(sel ? Color.WHITE : 0xFFB0BEC5);
                GradientDrawable bg = new GradientDrawable();
                bg.setCornerRadius(px(8));
                bg.setColor(sel ? selFill : 0xFF1B2430);
                bg.setStroke(px(1), sel ? selStroke : 0xFF2E3B4E);
                engBtns[i].setBackground(bg);
            }
            if (engine == ENGINE_DUALPASS) {
                engHint.setText("Dual-Pass (Oculus Single-Submit): renders L+R from exact same tick inside 1 Vulkan submission (zero arena stalls) with Shadow Reuse + UI-Once.");
            } else if (engine == ENGINE_DUALCAM) {
                engHint.setText("Dual-Cam AFR + Oculus ATW: true L/R 3D cameras with rotational Timewarp (fixes pan swim) & 30Hz shadow reuse for locked 60 fps.");
            } else {
                engHint.setText("Depth Reproj: 16/32/48-step edge-smoothed raymarch + bilateral disocclusion fill — fastest, works at 30-60 fps.");
            }

            int fovLvl = Math.min(4, (flags & FOV_MASK) >>> FOV_SHIFT);
            fovBtn.setText("HW Foveation: " + FOV_LABELS[fovLvl]);
            fovBtn.setTextColor(fovLvl > 0 ? Color.WHITE : 0xFFB0BEC5);
            GradientDrawable fbg = new GradientDrawable();
            fbg.setCornerRadius(px(8));
            fbg.setColor(fovLvl > 0 ? 0xFF00695C : 0xFF1B2430);
            fbg.setStroke(px(1), fovLvl > 0 ? 0xFF4DB6AC : 0xFF2E3B4E);
            fovBtn.setBackground(fbg);

            int farLvl = Math.min(4, (flags & FAR2D_MASK) >>> FAR2D_SHIFT);
            farBtn.setText("Far 2D: " + FAR2D_LABELS[farLvl]);
            farBtn.setTextColor(farLvl > 0 ? Color.WHITE : 0xFFB0BEC5);
            GradientDrawable rbg = new GradientDrawable();
            rbg.setCornerRadius(px(8));
            rbg.setColor(farLvl > 0 ? 0xFF00695C : 0xFF1B2430);
            rbg.setStroke(px(1), farLvl > 0 ? 0xFF4DB6AC : 0xFF2E3B4E);
            farBtn.setBackground(rbg);

            int dpOpt = Math.min(2, (flags & DPOPT_MASK) >>> DPOPT_SHIFT);
            if (engine == ENGINE_DUALPASS) {
                dpOptBtn.setText("Dual-Pass Oculus Opts: " + DPOPT_LABELS[dpOpt]);
            } else if (engine == ENGINE_DUALCAM) {
                dpOptBtn.setText("AFR Oculus Opts: " + AFR_OPT_LABELS[dpOpt]);
            } else {
                dpOptBtn.setText("Depth Reproj Quality: " + DEPTH_OPT_LABELS[dpOpt]);
            }
            dpOptBtn.setTextColor(dpOpt < 2 ? Color.WHITE : 0xFFB0BEC5);
            GradientDrawable dbg = new GradientDrawable();
            dbg.setCornerRadius(px(8));
            dbg.setColor(dpOpt == 0 ? 0xFF4A148C : (dpOpt == 1 ? 0xFF1565C0 : 0xFF1B2430));
            dbg.setStroke(px(1), dpOpt == 0 ? 0xFFCE93D8 : (dpOpt == 1 ? 0xFF64B5F6 : 0xFF2E3B4E));
            dpOptBtn.setBackground(dbg);
            dpOptBtn.setVisibility(View.VISIBLE);

            if (vrsTexelSize <= 0) {
                try {
                    float[] nv = new float[6];
                    TotkActivity.nativeGetSbs3d(nv);
                    vrsTexelSize = Math.round(nv[5]);
                } catch (Throwable ignored) {}
            }
            String vrsInfo = (vrsTexelSize > 0)
                    ? ("HW VRS Ready (" + vrsTexelSize + "x" + vrsTexelSize + " tiles on Adreno 830)")
                    : "HW VRS: Shader fallback";
            optHint.setText(vrsInfo + " — applies to all 3 engines. Far 2D flattens distant horizon to 2D.");

            dispStatus.setText(describeDisplay());
        };

        dialogRefreshHook = () -> {
            refreshModes.run();
            if (refreshXrRef[0] != null) refreshXrRef[0].run();
        };

        for (int i = 0; i < MODE_LABELS.length; i++) {
            final int idx = i;
            TextView btn = new TextView(activity);
            btn.setText(MODE_LABELS[i]);
            btn.setTextSize(13f);
            btn.setTypeface(Typeface.DEFAULT_BOLD);
            btn.setGravity(Gravity.CENTER);
            btn.setPadding(px(6), px(10), px(6), px(10));
            btn.setFocusable(true);
            btn.setClickable(true);
            btn.setOnClickListener(v -> {
                mode = idx;
                if (mode != MODE_OFF) lastActiveMode = mode;
                dialogRefreshHook.run();
                applyLive(true);
            });
            LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            if (i > 0) blp.leftMargin = px(6);
            modeRow.addView(btn, blp);
            modeBtns[i] = btn;
        }
        root.addView(modeRow);

        for (int i = 0; i < ENGINE_LABELS.length; i++) {
            final int idx = i;
            TextView btn = new TextView(activity);
            btn.setText(ENGINE_LABELS[i]);
            btn.setTextSize(12f);
            btn.setTypeface(Typeface.DEFAULT_BOLD);
            btn.setGravity(Gravity.CENTER);
            btn.setPadding(px(6), px(10), px(6), px(10));
            btn.setFocusable(true);
            btn.setClickable(true);
            btn.setOnClickListener(v -> {
                engine = idx;
                dialogRefreshHook.run();
                applyLive(true);
            });
            LinearLayout.LayoutParams elp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            if (i > 0) elp.leftMargin = px(6);
            engRow.addView(btn, elp);
            engBtns[i] = btn;
        }
        root.addView(engHdr);
        root.addView(engRow);
        root.addView(engHint);

        fovBtn.setOnClickListener(v -> {
            int cur = Math.min(4, (flags & FOV_MASK) >>> FOV_SHIFT);
            int next = (cur + 1) % FOV_LABELS.length;
            flags = (flags & ~FOV_MASK) | (next << FOV_SHIFT);
            dialogRefreshHook.run();
            applyLive(true);
        });
        farBtn.setOnClickListener(v -> {
            int cur = Math.min(4, (flags & FAR2D_MASK) >>> FAR2D_SHIFT);
            int next = (cur + 1) % FAR2D_LABELS.length;
            flags = (flags & ~FAR2D_MASK) | (next << FAR2D_SHIFT);
            dialogRefreshHook.run();
            applyLive(true);
        });
        dpOptBtn.setOnClickListener(v -> {
            int cur = Math.min(2, (flags & DPOPT_MASK) >>> DPOPT_SHIFT);
            int next = (cur + 1) % DPOPT_LABELS.length;
            flags = (flags & ~DPOPT_MASK) | (next << DPOPT_SHIFT);
            dialogRefreshHook.run();
            applyLive(true);
        });
        LinearLayout.LayoutParams flp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        rlp.leftMargin = px(8);
        optRow.addView(fovBtn, flp);
        optRow.addView(farBtn, rlp);
        root.addView(optHdr);
        root.addView(optRow);
        LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        dlp.topMargin = px(6);
        root.addView(dpOptBtn, dlp);
        root.addView(optHint);

        // Depth / Separation slider
        final TextView depthVal = new TextView(activity);
        final SeekBar depthBar = buildSliderRow(root, "3D Depth / IPD Separation", depthVal, Math.round(depthPct), val -> {
            depthPct = val;
            depthVal.setText(val + "%");
            applyLive(true);
        });

        // Convergence slider
        final TextView convVal = new TextView(activity);
        final SeekBar convBar = buildSliderRow(root, "Convergence (Focal Plane)", convVal, Math.round(convPct), val -> {
            convPct = val;
            convVal.setText(val + "%");
            applyLive(true);
        });

        TextView note = new TextView(activity);
        note.setText("Tip: Long-press the 3D pill to quick-toggle On/Off, or press L3+R3 on controller. All 3 engines keep the 2D HUD un-warped on top.");
        note.setTextColor(0xFF78909C);
        note.setTextSize(11f);
        note.setPadding(0, px(12), 0, px(10));
        root.addView(note);

        // Bottom actions: Reset Defaults + Close
        LinearLayout actions = new LinearLayout(activity);
        actions.setOrientation(LinearLayout.HORIZONTAL);
        actions.setGravity(Gravity.END);

        TextView resetBtn = makeActionBtn("Reset Sliders", 0xFF263238, 0xFFCFD8DC);
        resetBtn.setOnClickListener(v -> {
            depthPct = 40f;
            convPct = 35f;
            depthBar.setProgress(40);
            convBar.setProgress(35);
            depthVal.setText("40%");
            convVal.setText("35%");
            applyLive(true);
        });
        actions.addView(resetBtn);

        TextView closeBtn = makeActionBtn("Done", 0xFF00838F, Color.WHITE);
        LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        clp.leftMargin = px(10);
        closeBtn.setOnClickListener(v -> {
            if (dialog != null) dialog.dismiss();
        });
        actions.addView(closeBtn, clp);
        root.addView(actions);

        refreshModes.run();

        ScrollView scroll = new ScrollView(activity);
        scroll.addView(root);

        AlertDialog.Builder b = new AlertDialog.Builder(activity, android.R.style.Theme_DeviceDefault_Dialog_NoActionBar);
        b.setView(scroll);
        dialog = b.create();
        if (dialog.getWindow() != null) {
            dialog.getWindow().setDimAmount(0.25f);
            dialog.getWindow().setBackgroundDrawableResource(android.R.color.transparent);
        }
        dialog.show();
    }

    private interface IntConsumer { void accept(int value); }

    private SeekBar buildSliderRow(LinearLayout parent, String label, TextView valView, int initial, IntConsumer onChange) {
        LinearLayout hdr = new LinearLayout(activity);
        hdr.setOrientation(LinearLayout.HORIZONTAL);
        hdr.setPadding(0, px(14), 0, px(4));

        TextView lbl = new TextView(activity);
        lbl.setText(label);
        lbl.setTextColor(0xFFCFD8DC);
        lbl.setTextSize(13f);
        hdr.addView(lbl, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        valView.setText(initial + "%");
        valView.setTextColor(0xFF4DD0E1);
        valView.setTextSize(13f);
        valView.setTypeface(Typeface.DEFAULT_BOLD);
        hdr.addView(valView);
        parent.addView(hdr);

        LinearLayout ctrl = new LinearLayout(activity);
        ctrl.setOrientation(LinearLayout.HORIZONTAL);
        ctrl.setGravity(Gravity.CENTER_VERTICAL);

        SeekBar bar = new SeekBar(activity);
        bar.setMax(100);
        bar.setProgress(initial);

        TextView minus = makeStepBtn("-");
        minus.setOnClickListener(v -> {
            int next = Math.max(0, bar.getProgress() - 5);
            bar.setProgress(next);
            onChange.accept(next);
        });
        TextView plus = makeStepBtn("+");
        plus.setOnClickListener(v -> {
            int next = Math.min(100, bar.getProgress() + 5);
            bar.setProgress(next);
            onChange.accept(next);
        });

        bar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar seekBar, int progress, boolean fromUser) {
                if (fromUser) onChange.accept(progress);
            }
            @Override public void onStartTrackingTouch(SeekBar seekBar) {}
            @Override public void onStopTrackingTouch(SeekBar seekBar) {}
        });

        ctrl.addView(minus);
        LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        blp.leftMargin = px(6);
        blp.rightMargin = px(6);
        ctrl.addView(bar, blp);
        ctrl.addView(plus);
        parent.addView(ctrl);
        return bar;
    }

    private TextView makeStepBtn(String txt) {
        TextView b = new TextView(activity);
        b.setText(txt);
        b.setTextColor(Color.WHITE);
        b.setTextSize(15f);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setGravity(Gravity.CENTER);
        b.setWidth(px(34));
        b.setHeight(px(32));
        b.setFocusable(true);
        b.setClickable(true);
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(px(6));
        bg.setColor(0xFF1E2936);
        bg.setStroke(px(1), 0xFF37474F);
        b.setBackground(bg);
        return b;
    }

    private TextView makeActionBtn(String txt, int fillColor, int textColor) {
        TextView b = new TextView(activity);
        b.setText(txt);
        b.setTextColor(textColor);
        b.setTextSize(13f);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setGravity(Gravity.CENTER);
        b.setPadding(px(14), px(9), px(14), px(9));
        b.setFocusable(true);
        b.setClickable(true);
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(px(8));
        bg.setColor(fillColor);
        b.setBackground(bg);
        return b;
    }

    private String describeDisplay() {
        if (xrBridge != null && (xrBridge.isAttached() || xrBridge.findExternalDisplay() != null)) return xrBridge.describeStatus();
        Display d = activity.getWindow() != null ? activity.getWindow().getDecorView().getDisplay() : null;
        if (d == null) return "Display: Active";
        Display.Mode cur = d.getMode();
        int w = cur != null ? cur.getPhysicalWidth() : 0;
        int h = cur != null ? cur.getPhysicalHeight() : 0;
        boolean has3840 = findFullSbsMode(d) != null;
        boolean isWide = h > 0 && w >= h * 3;
        if (isWide) return "Display: " + w + "x" + h + " (32:9 Full-SBS Ready)";
        if (has3840) return "Display: " + w + "x" + h + " (3840x1080 Full-SBS Mode Available)";
        return "Display: " + w + "x" + h + " (Half-SBS Compatible)";
    }

    private static Display.Mode findFullSbsMode(Display display) {
        if (display == null) return null;
        Display.Mode best = null;
        for (Display.Mode m : display.getSupportedModes()) {
            int w = m.getPhysicalWidth(), h = m.getPhysicalHeight();
            if (w >= 3800 && h >= 1000 && w >= h * 3) {
                if (best == null || m.getRefreshRate() > best.getRefreshRate()) best = m;
            }
        }
        return best;
    }

    private void applyDisplayMode() {
        if (activity.getWindow() == null) return;
        Display d = activity.getWindow().getDecorView().getDisplay();
        if (d == null) return;
        int wantId = 0;
        if (mode == MODE_FULL || mode == MODE_AUTO) {
            Display.Mode fullMode = findFullSbsMode(d);
            if (fullMode != null) wantId = fullMode.getModeId();
        }
        WindowManager.LayoutParams lp = activity.getWindow().getAttributes();
        if (lp.preferredDisplayModeId != wantId) {
            lp.preferredDisplayModeId = wantId;
            activity.getWindow().setAttributes(lp);
            Log.i("TotkSbs3d", "Requested preferredDisplayModeId=" + wantId);
        }
    }

    private void applyLive(boolean save) {
        try {
            TotkActivity.nativeSetSbs3d(mode, depthPct, convPct, engine, flags);
        } catch (Throwable t) {
            Log.w("TotkSbs3d", "nativeSetSbs3d failed", t);
        }
        updatePillStyle();
        applyDisplayMode();
        if (save) persistSettings();
    }

    private void persistSettings() {
        SharedPreferences sp = activity.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        sp.edit()
                .putInt("mode", mode)
                .putInt("engine", engine)
                .putInt("flags", flags)
                .putInt("lastActiveMode", lastActiveMode)
                .putFloat("depth", depthPct)
                .putFloat("conv", convPct)
                .apply();

        // Also persist to <gameDir>/totk.env so settings survive across sessions and match S25Tweaks
        try {
            File gameDir = StorageLocation.gameDir(activity);
            if (gameDir == null) return;
            File envFile = new File(gameDir, "totk.env");
            Map<String, String> map = new LinkedHashMap<>();
            if (envFile.isFile()) {
                for (String raw : Files.readAllLines(envFile.toPath(), StandardCharsets.UTF_8)) {
                    String line = raw.trim();
                    if (line.isEmpty() || line.startsWith("#")) continue;
                    int eq = line.indexOf('=');
                    if (eq <= 0) continue;
                    map.put(line.substring(0, eq).trim(), line.substring(eq + 1).trim());
                }
            }
            if (mode == MODE_OFF) map.remove("TOTK_SBS3D");
            else map.put("TOTK_SBS3D", MODE_ENV[mode]);
            if (engine == ENGINE_DEPTH) map.remove("TOTK_SBS3D_ENGINE");
            else map.put("TOTK_SBS3D_ENGINE", ENGINE_ENV[engine]);
            int fovLvl = Math.min(4, (flags & FOV_MASK) >>> FOV_SHIFT);
            if (fovLvl > 0) map.put("TOTK_SBS3D_FOVEATION", String.valueOf(fovLvl));
            else map.remove("TOTK_SBS3D_FOVEATION");
            int farLvl = Math.min(4, (flags & FAR2D_MASK) >>> FAR2D_SHIFT);
            if (farLvl > 0) map.put("TOTK_SBS3D_FAR2D", String.valueOf(farLvl));
            else map.remove("TOTK_SBS3D_FAR2D");
            int dpOpt = Math.min(2, (flags & DPOPT_MASK) >>> DPOPT_SHIFT);
            if (dpOpt > 0) map.put("TOTK_SBS3D_DPOPT", String.valueOf(dpOpt));
            else map.remove("TOTK_SBS3D_DPOPT");
            map.put("TOTK_SBS3D_DEPTH", String.valueOf(Math.round(depthPct)));
            map.put("TOTK_SBS3D_CONVERGENCE", String.valueOf(Math.round(convPct)));

            StringBuilder sb = new StringBuilder();
            for (Map.Entry<String, String> e : map.entrySet()) {
                sb.append(e.getKey()).append('=').append(e.getValue()).append('\n');
            }
            File tmp = new File(gameDir, "totk.env.tmp");
            try (FileOutputStream out = new FileOutputStream(tmp)) {
                out.write(sb.toString().getBytes(StandardCharsets.UTF_8));
                out.getFD().sync();
            }
            if (!tmp.renameTo(envFile)) {
                try (FileOutputStream out = new FileOutputStream(envFile)) {
                    out.write(sb.toString().getBytes(StandardCharsets.UTF_8));
                    out.getFD().sync();
                }
                tmp.delete();
            }
        } catch (Throwable t) {
            Log.w("TotkSbs3d", "Failed to persist SBS 3D settings to totk.env", t);
        }
    }

    private static float clamp(float v, float lo, float hi) {
        if (!Float.isFinite(v)) return lo;
        return Math.max(lo, Math.min(hi, v));
    }
}
