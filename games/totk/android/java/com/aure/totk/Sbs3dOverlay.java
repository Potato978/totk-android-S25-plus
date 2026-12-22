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
 *   - Independent Render & Fix Toggles:
 *       * Center-Camera Shadow Lock (fixes mismatched shrine/world shadows)
 *       * Shadow-Map Reuse on Pass 2
 *       * Menu-Safe UI-Once
 *       * True 3D Behind Translucent Dialogue Boxes
 *       * Volumetric / Castle Gloom invP + invVP Matrix Sync
 *       * Swap Eyes (L/R)
 *       * Smooth Multi-Ring Hardware VRS Foveation (3D-only, never over UI, zero vignette) + Center Radius slider
 *       * Far-2D Horizon Cutoff & HUD Depth Offset slider
 */
final class Sbs3dOverlay {
    static final int MODE_OFF  = 0;
    static final int MODE_HALF = 1;
    static final int MODE_FULL = 2;
    static final int MODE_AUTO = 3;

    static final int ENGINE_DEPTH    = 0;
    static final int ENGINE_DUALCAM  = 1;
    static final int ENGINE_DUALPASS = 2;

    static final int FOV_SHIFT            = 0;
    static final int FOV_MASK             = 0x00007;
    static final int FAR2D_SHIFT          = 3;
    static final int FAR2D_MASK           = 0x00038;
    static final int FLAG_NO_SHADOW_REUSE = 0x00040;
    static final int FLAG_NO_UI_ONCE      = 0x00080;
    static final int FLAG_SHADOW_PER_EYE  = 0x00100;
    static final int FLAG_NO_INV_MAT_SYNC = 0x00200;
    static final int FLAG_FLAT_DIALOG_BOX = 0x00400;
    static final int FLAG_SWAP_EYES       = 0x00800;
    static final int FOVRAD_SHIFT         = 12;
    static final int FOVRAD_MASK          = 0x07000;
    static final int QUAL_SHIFT           = 15;
    static final int QUAL_MASK            = 0x18000;
    static final int HUDDEPTH_SHIFT       = 17;
    static final int HUDDEPTH_MASK        = 0xE0000;
    static final int FLAGS_VALID          = 0xFFFFF;

    private static final String PREFS = "totk_sbs3d_prefs";
    private static final String[] MODE_LABELS      = {"Off", "Half-SBS", "Full-SBS", "Auto"};
    private static final String[] MODE_ENV         = {"", "half", "full", "auto"};
    private static final String[] ENGINE_LABELS    = {"Depth Reproj", "Dual-Cam AFR", "Dual-Pass"};
    private static final String[] ENGINE_ENV       = {"", "dualcam", "dualpass"};
    private static final String[] FOV_LABELS       = {"Off", "Subtle (1x2)", "Balanced (2x2)", "Strong (2x4)", "Ultra (4x4)"};
    private static final String[] FAR2D_LABELS     = {"Off", "Sky >150m", "Far >75m", "Mid >35m", "Near >18m"};
    private static final String[] DEPTH_OPT_LABELS = {"Balanced (32-step)", "Ultra (48-step + Fill)", "Fast (16-step)"};
    private static final String[] AFR_OPT_LABELS   = {"ATW + 30Hz Shadows", "ATW Only (60Hz)", "Off (Raw AFR)"};
    private static final int[]    FOV_RAD_PCT      = {50, 25, 35, 45, 55, 65, 75};
    private static final int[]    FOV_RAD_SLIDER_TO_IDX = {1, 2, 3, 0, 4, 5, 6}; // slider 0..6 -> 25..75%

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

    private static int radIdxToSlider(int radIdx) {
        for (int i = 0; i < FOV_RAD_SLIDER_TO_IDX.length; i++) {
            if (FOV_RAD_SLIDER_TO_IDX[i] == radIdx) return i;
        }
        return 3; // 50%
    }

    private void loadInitialState() {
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
        boolean glassesPresent = xrBridge != null
                && (xrBridge.isAttached() || xrBridge.isXrealAirConnected() || xrBridge.findExternalDisplay() != null);
        pillButton.setVisibility(glassesPresent ? View.VISIBLE : View.GONE);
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
        updatePillStyle();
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

    private TextView makeToggleBtn() {
        TextView b = new TextView(activity);
        b.setTextSize(11.5f);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setGravity(Gravity.CENTER);
        b.setPadding(px(7), px(9), px(7), px(9));
        b.setFocusable(true);
        b.setClickable(true);
        return b;
    }

    private void styleToggle(TextView b, String text, boolean active, int activeFill, int activeStroke) {
        b.setText(text);
        b.setTextColor(active ? Color.WHITE : 0xFFB0BEC5);
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(px(8));
        bg.setColor(active ? activeFill : 0xFF1B2430);
        bg.setStroke(px(1), active ? activeStroke : 0xFF2E3B4E);
        b.setBackground(bg);
    }

    private LinearLayout makePairRow(TextView left, TextView right, int topMarginDp) {
        LinearLayout row = new LinearLayout(activity);
        row.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams lp1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        LinearLayout.LayoutParams lp2 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        lp2.leftMargin = px(7);
        row.addView(left, lp1);
        row.addView(right, lp2);
        LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rlp.topMargin = px(topMarginDp);
        row.setLayoutParams(rlp);
        return row;
    }

    private TextView makeSectionHdr(String text, int topMarginDp) {
        TextView h = new TextView(activity);
        h.setText(text);
        h.setTextColor(0xFFB0BEC5);
        h.setTextSize(12f);
        h.setPadding(0, px(topMarginDp), 0, px(5));
        return h;
    }

    void showDialog() {
        if (activity.isFinishing() || activity.isDestroyed()) return;
        if (dialog != null && dialog.isShowing()) return;

        LinearLayout root = new LinearLayout(activity);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(px(16), px(14), px(16), px(12));
        root.setBackgroundColor(0xFF10161E);

        TextView title = new TextView(activity);
        title.setText("Stereoscopic 3D (SBS) — XR Glasses");
        title.setTextColor(0xFFE8F4FA);
        title.setTextSize(16.5f);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        root.addView(title);

        TextView dispStatus = new TextView(activity);
        dispStatus.setText(describeDisplay());
        dispStatus.setTextColor(0xFF81D4FA);
        dispStatus.setTextSize(11.5f);
        dispStatus.setPadding(0, px(3), 0, px(10));
        root.addView(dispStatus);

        final Runnable[] refreshXrRef = new Runnable[1];
        if (xrBridge != null) {
            TextView autoBtn = makeToggleBtn();
            TextView xrBtn = makeToggleBtn();
            Runnable refreshXr = () -> {
                boolean autoOn = xrBridge.isAutoMode();
                styleToggle(autoBtn,
                        autoOn ? "Auto XR Full-SBS on Plug-In: ON" : "Auto XR Full-SBS on Plug-In: OFF",
                        autoOn, 0xFF00695C, 0xFF4DB6AC);
                boolean active = xrBridge.isEnabled();
                boolean hasExt = xrBridge.findExternalDisplay() != null;
                styleToggle(xrBtn,
                        active ? (xrBridge.isAttached() ? "Direct XR Output: ON (Return)" : "Direct XR: Waiting...")
                               : (hasExt ? "Send to XR Glasses (No DeX)" : "Direct XR (Plug In Glasses)"),
                        active, 0xFF2E7D32, active ? 0xFF66BB6A : (hasExt ? 0xFF4DD0E1 : 0xFF37474F));
                dispStatus.setText(describeDisplay());
            };
            refreshXrRef[0] = refreshXr;
            autoBtn.setOnClickListener(v -> { xrBridge.setAutoMode(!xrBridge.isAutoMode()); refreshXr.run(); });
            xrBtn.setOnClickListener(v -> {
                if (xrBridge.isEnabled() && !xrBridge.isAttached()) xrBridge.refresh();
                else xrBridge.setEnabled(!xrBridge.isEnabled());
                refreshXr.run();
            });
            refreshXr.run();
            root.addView(makePairRow(autoBtn, xrBtn, 0));
        }

        // Mode & Engine rows
        root.addView(makeSectionHdr("3D Mode (L3 + R3 shortcut)", 10));
        LinearLayout modeRow = new LinearLayout(activity);
        modeRow.setOrientation(LinearLayout.HORIZONTAL);
        TextView[] modeBtns = new TextView[MODE_LABELS.length];

        LinearLayout engRow = new LinearLayout(activity);
        engRow.setOrientation(LinearLayout.HORIZONTAL);
        TextView[] engBtns = new TextView[ENGINE_LABELS.length];

        TextView engHint = new TextView(activity);
        engHint.setTextColor(0xFF90A4AE);
        engHint.setTextSize(10.5f);
        engHint.setPadding(0, px(4), 0, 0);

        // Independent Dual-Pass / Render Fix toggles
        TextView shadowCamBtn = makeToggleBtn();
        TextView shadowReuseBtn = makeToggleBtn();
        TextView uiOnceBtn = makeToggleBtn();
        TextView dialog3dBtn = makeToggleBtn();
        TextView invMatBtn = makeToggleBtn();
        TextView swapEyesBtn = makeToggleBtn();

        // Hardware VRS Foveation + Far-2D + Engine Quality
        TextView fovBtn = makeToggleBtn();
        TextView farBtn = makeToggleBtn();
        TextView qualBtn = makeToggleBtn();
        TextView vrsStatusHint = new TextView(activity);
        vrsStatusHint.setTextColor(0xFF90A4AE);
        vrsStatusHint.setTextSize(10.5f);
        vrsStatusHint.setPadding(0, px(4), 0, 0);

        Runnable refreshModes = () -> {
            for (int i = 0; i < modeBtns.length; i++) {
                styleToggle(modeBtns[i], MODE_LABELS[i], i == mode, 0xFF00838F, 0xFF4DD0E1);
            }
            for (int i = 0; i < engBtns.length; i++) {
                int fill = (i == ENGINE_DUALPASS) ? 0xFF6A1B9A : (i == ENGINE_DUALCAM ? 0xFF1565C0 : 0xFF00838F);
                int stroke = (i == ENGINE_DUALPASS) ? 0xFFCE93D8 : (i == ENGINE_DUALCAM ? 0xFF64B5F6 : 0xFF4DD0E1);
                styleToggle(engBtns[i], ENGINE_LABELS[i], i == engine, fill, stroke);
            }
            if (engine == ENGINE_DUALPASS) {
                engHint.setText("Dual-Pass (Recommended): true same-tick L+R 3D with center-cam shadows, invP/invVP gloom sync & stereo dialogue boxes.");
            } else if (engine == ENGINE_DUALCAM) {
                engHint.setText("Dual-Cam AFR: alternating L/R cameras with rotational Timewarp & 30Hz shadow reuse.");
            } else {
                engHint.setText("Depth Reproj: single-pass depth raymarch — fastest, works at 30-60 fps.");
            }

            boolean centerShadow = (flags & FLAG_SHADOW_PER_EYE) == 0;
            styleToggle(shadowCamBtn, "Shadows: " + (centerShadow ? "Center Lock" : "Per-Eye"), centerShadow, 0xFF4A148C, 0xFFCE93D8);

            boolean shadowReuse = (flags & FLAG_NO_SHADOW_REUSE) == 0;
            styleToggle(shadowReuseBtn, "Shadow Reuse: " + (shadowReuse ? "ON" : "OFF"), shadowReuse, 0xFF00695C, 0xFF4DB6AC);

            boolean uiOnce = (flags & FLAG_NO_UI_ONCE) == 0;
            styleToggle(uiOnceBtn, "UI-Once (Safe): " + (uiOnce ? "ON" : "OFF"), uiOnce, 0xFF00695C, 0xFF4DB6AC);

            boolean smartDialog = (flags & FLAG_FLAT_DIALOG_BOX) == 0;
            styleToggle(dialog3dBtn, "Dialogue 3D: " + (smartDialog ? "True 3D" : "Flat Box"), smartDialog, 0xFF4A148C, 0xFFCE93D8);

            boolean invSync = (flags & FLAG_NO_INV_MAT_SYNC) == 0;
            styleToggle(invMatBtn, "Gloom/Fog Sync: " + (invSync ? "ON" : "OFF"), invSync, 0xFF4A148C, 0xFFCE93D8);

            boolean swapEyes = (flags & FLAG_SWAP_EYES) != 0;
            styleToggle(swapEyesBtn, "Eyes: " + (swapEyes ? "Swapped (R/L)" : "Normal (L/R)"), swapEyes, 0xFFBF360C, 0xFFFF8A65);

            int fovLvl = Math.min(4, (flags & FOV_MASK) >>> FOV_SHIFT);
            styleToggle(fovBtn, "HW VRS: " + FOV_LABELS[fovLvl], fovLvl > 0, 0xFF00695C, 0xFF4DB6AC);

            int farLvl = Math.min(4, (flags & FAR2D_MASK) >>> FAR2D_SHIFT);
            styleToggle(farBtn, "Far 2D: " + FAR2D_LABELS[farLvl], farLvl > 0, 0xFF00695C, 0xFF4DB6AC);

            int qual = Math.min(2, (flags & QUAL_MASK) >>> QUAL_SHIFT);
            if (engine == ENGINE_DUALPASS) {
                qualBtn.setVisibility(View.GONE);
            } else if (engine == ENGINE_DUALCAM) {
                qualBtn.setVisibility(View.VISIBLE);
                styleToggle(qualBtn, "AFR Mode: " + AFR_OPT_LABELS[qual], qual < 2, 0xFF1565C0, 0xFF64B5F6);
            } else {
                qualBtn.setVisibility(View.VISIBLE);
                styleToggle(qualBtn, "Depth Quality: " + DEPTH_OPT_LABELS[qual], qual < 2, 0xFF1565C0, 0xFF64B5F6);
            }

            if (vrsTexelSize <= 0) {
                try {
                    float[] nv = new float[6];
                    TotkActivity.nativeGetSbs3d(nv);
                    vrsTexelSize = Math.round(nv[5]);
                } catch (Throwable ignored) {}
            }
            vrsStatusHint.setText(vrsTexelSize > 0
                    ? ("Hardware VRS (" + vrsTexelSize + "x" + vrsTexelSize + " tiles): 3D geometry only, never blurs UI, zero vignette.")
                    : "Hardware VRS unavailable on this driver (zero blur applied).");

            dispStatus.setText(describeDisplay());
        };

        dialogRefreshHook = () -> {
            refreshModes.run();
            if (refreshXrRef[0] != null) refreshXrRef[0].run();
        };

        for (int i = 0; i < MODE_LABELS.length; i++) {
            final int idx = i;
            TextView btn = makeToggleBtn();
            btn.setTextSize(12.5f);
            btn.setOnClickListener(v -> {
                mode = idx;
                if (mode != MODE_OFF) lastActiveMode = mode;
                dialogRefreshHook.run();
                applyLive(true);
            });
            LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            if (i > 0) blp.leftMargin = px(5);
            modeRow.addView(btn, blp);
            modeBtns[i] = btn;
        }
        root.addView(modeRow);

        root.addView(makeSectionHdr("3D Engine (Live Switch)", 10));
        for (int i = 0; i < ENGINE_LABELS.length; i++) {
            final int idx = i;
            TextView btn = makeToggleBtn();
            btn.setOnClickListener(v -> {
                engine = idx;
                dialogRefreshHook.run();
                applyLive(true);
            });
            LinearLayout.LayoutParams elp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            if (i > 0) elp.leftMargin = px(5);
            engRow.addView(btn, elp);
            engBtns[i] = btn;
        }
        root.addView(engRow);
        root.addView(engHint);

        // Wire independent toggles
        shadowCamBtn.setOnClickListener(v -> { flags ^= FLAG_SHADOW_PER_EYE; dialogRefreshHook.run(); applyLive(true); });
        shadowReuseBtn.setOnClickListener(v -> { flags ^= FLAG_NO_SHADOW_REUSE; dialogRefreshHook.run(); applyLive(true); });
        uiOnceBtn.setOnClickListener(v -> { flags ^= FLAG_NO_UI_ONCE; dialogRefreshHook.run(); applyLive(true); });
        dialog3dBtn.setOnClickListener(v -> { flags ^= FLAG_FLAT_DIALOG_BOX; dialogRefreshHook.run(); applyLive(true); });
        invMatBtn.setOnClickListener(v -> { flags ^= FLAG_NO_INV_MAT_SYNC; dialogRefreshHook.run(); applyLive(true); });
        swapEyesBtn.setOnClickListener(v -> { flags ^= FLAG_SWAP_EYES; dialogRefreshHook.run(); applyLive(true); });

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
        qualBtn.setOnClickListener(v -> {
            int cur = Math.min(2, (flags & QUAL_MASK) >>> QUAL_SHIFT);
            int next = (cur + 1) % 3;
            flags = (flags & ~QUAL_MASK) | (next << QUAL_SHIFT);
            dialogRefreshHook.run();
            applyLive(true);
        });

        root.addView(makeSectionHdr("Stereo Fixes & Render Pipeline (Independent)", 10));
        root.addView(makePairRow(shadowCamBtn, shadowReuseBtn, 0));
        root.addView(makePairRow(uiOnceBtn, dialog3dBtn, 6));
        root.addView(makePairRow(invMatBtn, swapEyesBtn, 6));

        root.addView(makeSectionHdr("Hardware VRS Foveation & Horizon", 10));
        root.addView(makePairRow(fovBtn, farBtn, 0));
        LinearLayout.LayoutParams qlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        qlp.topMargin = px(6);
        root.addView(qualBtn, qlp);
        root.addView(vrsStatusHint);

        // Sliders
        final TextView depthVal = new TextView(activity);
        final SeekBar depthBar = buildSliderRow(root, "3D Depth / IPD Separation", depthVal, 100, 5, Math.round(depthPct), "%", val -> {
            depthPct = val;
            depthVal.setText(val + "%");
            applyLive(true);
        });

        final TextView convVal = new TextView(activity);
        final SeekBar convBar = buildSliderRow(root, "Convergence (Focal Plane)", convVal, 100, 5, Math.round(convPct), "%", val -> {
            convPct = val;
            convVal.setText(val + "%");
            applyLive(true);
        });

        int initRadIdx = Math.min(6, (flags & FOVRAD_MASK) >>> FOVRAD_SHIFT);
        int initRadSlider = radIdxToSlider(initRadIdx);
        final TextView radVal = new TextView(activity);
        final SeekBar radBar = buildSliderRow(root, "VRS Clear-Center Radius (1x1 Zone)", radVal, 6, 1, initRadSlider, "", val -> {
            int idx = FOV_RAD_SLIDER_TO_IDX[Math.max(0, Math.min(6, val))];
            flags = (flags & ~FOVRAD_MASK) | (idx << FOVRAD_SHIFT);
            radVal.setText(FOV_RAD_PCT[idx] + "%");
            applyLive(true);
        });
        radVal.setText(FOV_RAD_PCT[initRadIdx] + "%");

        int initHudDepth = Math.min(7, (flags & HUDDEPTH_MASK) >>> HUDDEPTH_SHIFT);
        final TextView hudVal = new TextView(activity);
        final SeekBar hudBar = buildSliderRow(root, "HUD Depth Offset (0 = Screen Plane)", hudVal, 7, 1, initHudDepth, "", val -> {
            int hd = Math.max(0, Math.min(7, val));
            flags = (flags & ~HUDDEPTH_MASK) | (hd << HUDDEPTH_SHIFT);
            hudVal.setText(hd == 0 ? "Flat" : ("+" + hd));
            applyLive(true);
        });
        hudVal.setText(initHudDepth == 0 ? "Flat" : ("+" + initHudDepth));

        TextView note = new TextView(activity);
        note.setText("Tip: L3+R3 opens this menu anytime. Press L+R+Minus on controller to clean map memory.");
        note.setTextColor(0xFF78909C);
        note.setTextSize(10.5f);
        note.setPadding(0, px(10), 0, px(8));
        root.addView(note);

        LinearLayout actions = new LinearLayout(activity);
        actions.setOrientation(LinearLayout.HORIZONTAL);
        actions.setGravity(Gravity.END);

        TextView resetBtn = makeActionBtn("Reset Defaults", 0xFF263238, 0xFFCFD8DC);
        resetBtn.setOnClickListener(v -> {
            depthPct = 40f;
            convPct = 35f;
            flags = 0;
            depthBar.setProgress(40);
            convBar.setProgress(35);
            radBar.setProgress(3);
            hudBar.setProgress(0);
            depthVal.setText("40%");
            convVal.setText("35%");
            radVal.setText("50%");
            hudVal.setText("Flat");
            dialogRefreshHook.run();
            applyLive(true);
        });
        TextView cleanMapBtn = makeActionBtn("Clean Map Mem", 0xFF1B5E20, Color.WHITE);
        cleanMapBtn.setOnClickListener(v -> {
            if (activity instanceof TotkActivity) ((TotkActivity) activity).triggerVmaFlush();
        });
        actions.addView(cleanMapBtn);

        LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rlp.leftMargin = px(8);
        actions.addView(resetBtn, rlp);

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

    private SeekBar buildSliderRow(LinearLayout parent, String label, TextView valView,
                                   int max, int step, int initial, String suffix, IntConsumer onChange) {
        LinearLayout hdr = new LinearLayout(activity);
        hdr.setOrientation(LinearLayout.HORIZONTAL);
        hdr.setPadding(0, px(11), 0, px(3));

        TextView lbl = new TextView(activity);
        lbl.setText(label);
        lbl.setTextColor(0xFFCFD8DC);
        lbl.setTextSize(12.5f);
        hdr.addView(lbl, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        valView.setText(initial + suffix);
        valView.setTextColor(0xFF4DD0E1);
        valView.setTextSize(12.5f);
        valView.setTypeface(Typeface.DEFAULT_BOLD);
        hdr.addView(valView);
        parent.addView(hdr);

        LinearLayout ctrl = new LinearLayout(activity);
        ctrl.setOrientation(LinearLayout.HORIZONTAL);
        ctrl.setGravity(Gravity.CENTER_VERTICAL);

        SeekBar bar = new SeekBar(activity);
        bar.setMax(max);
        bar.setProgress(initial);

        TextView minus = makeStepBtn("-");
        minus.setOnClickListener(v -> {
            int next = Math.max(0, bar.getProgress() - step);
            bar.setProgress(next);
            onChange.accept(next);
        });
        TextView plus = makeStepBtn("+");
        plus.setOnClickListener(v -> {
            int next = Math.min(max, bar.getProgress() + step);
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
        b.setHeight(px(30));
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
            if (flags != 0) map.put("TOTK_SBS3D_FLAGS", "0x" + Integer.toHexString(flags));
            else map.remove("TOTK_SBS3D_FLAGS");
            int fovLvl = Math.min(4, (flags & FOV_MASK) >>> FOV_SHIFT);
            if (fovLvl > 0) map.put("TOTK_SBS3D_FOVEATION", String.valueOf(fovLvl));
            else map.remove("TOTK_SBS3D_FOVEATION");
            int farLvl = Math.min(4, (flags & FAR2D_MASK) >>> FAR2D_SHIFT);
            if (farLvl > 0) map.put("TOTK_SBS3D_FAR2D", String.valueOf(farLvl));
            else map.remove("TOTK_SBS3D_FAR2D");
            map.remove("TOTK_SBS3D_DPOPT");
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
