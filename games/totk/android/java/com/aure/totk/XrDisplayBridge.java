package com.aure.totk;

import android.app.Activity;
import android.app.Presentation;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.hardware.display.DisplayManager;
import android.hardware.usb.UsbDevice;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Display;
import android.view.Gravity;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.TextView;

/**
 * Hooks the game's Vulkan presenter directly into external XR glasses (XREAL Air 2 / One)
 * via Android's Presentation API — completely bypassing Samsung DeX and requiring NO Shizuku.
 *
 * Follows official Android Presentation & XREAL Air 2 3840x1080 Full-SBS specifications:
 * - Fullscreen no-title-bar Presentation theme with edge-to-edge system bar hiding and
 *   SurfaceHolder.setFixedSize(physW, physH) so left [0..1919] and right [1920..3839] eyes
 *   map 1:1 with zero dialog padding, inset shift, or aspect distortion.
 * - Survives live 2D <-> 3D DisplayPort re-enumeration (which drops and re-adds the display
 *   1.5-3.0s later while USB stays connected) with automatic re-attach retries.
 * - Pure 3D game output on glasses (no phone touch UI); touch pad + 3D pill stay on phone.
 */
final class XrDisplayBridge implements DisplayManager.DisplayListener {
    private static final String TAG = "TotkXrDisplay";
    private static final String PREFS = "totk_sbs3d_prefs";

    interface Listener {
        void onXrStateChanged();
        void onXrAttachChanged(boolean attached, int width, int height, boolean isXrealAir);
    }

    private final Activity activity;
    private final DisplayManager dm;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Listener listener;
    private final XrealAirHid xrealHid;

    private boolean autoMode;
    private boolean enabled;
    private boolean hidRequestedForSession;
    private boolean lastNotifiedAttached;
    private int lastNotifiedW, lastNotifiedH;

    private XrPresentation presentation;
    private int activeDisplayId = -1;
    private int activeWidth, activeHeight;
    private int dismissRetries;
    private FrameLayout phoneBackdrop;
    private TextView phoneBackdropLabel;
    private boolean closed;
    private String lastError = "";

    private static void log(String msg) {
        Log.i(TAG, msg);
        System.err.println("[xr-display] " + msg);
    }

    XrDisplayBridge(Activity activity, Listener listener) {
        this.activity = activity;
        this.listener = listener;
        this.dm = (DisplayManager) activity.getSystemService(Context.DISPLAY_SERVICE);
        this.xrealHid = new XrealAirHid(activity, this::notifyStateChanged);

        SharedPreferences sp = activity.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        boolean envDisable = "0".equals(System.getenv("TOTK_XR_AUTO"));
        this.autoMode = !envDisable && sp.getBoolean("xrAutoMode", true);

        if (dm != null) dm.registerDisplayListener(this, main);
        // Check if glasses are already plugged in at launch
        main.postDelayed(this::checkAutoAttach, 450);
    }

    boolean isAutoMode() { return autoMode; }
    boolean isEnabled() { return enabled; }
    boolean isAttached() { return presentation != null && presentation.isShowing() && activeDisplayId > 0; }
    int getActiveWidth() { return activeWidth; }
    int getActiveHeight() { return activeHeight; }
    boolean isXrealAirConnected() { return xrealHid.findGlasses() != null; }

    void setAutoMode(boolean auto) {
        if (closed) return;
        this.autoMode = auto;
        activity.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putBoolean("xrAutoMode", auto).apply();
        if (auto) {
            hidRequestedForSession = false;
            dismissRetries = 0;
            checkAutoAttach();
        }
        notifyStateChanged();
    }

    void onActivityResumed() {
        if (closed) return;
        dismissRetries = 0;
        if ((autoMode || enabled) && !isAttached()) {
            scheduleAttachRetries();
        }
    }

    void setEnabled(boolean enable) {
        if (closed) return;
        this.enabled = enable;
        this.lastError = "";
        this.dismissRetries = 0;
        if (enable) {
            maybeSwitchAirTo3d();
            refresh();
        } else {
            detach();
            xrealHid.restore2dIfSwitched();
            notifyStateChanged();
        }
    }

    void triggerAir3dSwitch() {
        if (closed) return;
        hidRequestedForSession = true;
        xrealHid.requestFullSbs3d();
    }

    private void checkAutoAttach() {
        if (closed || !autoMode) return;
        Display ext = findExternalDisplay();
        if (ext != null) {
            enabled = true;
            maybeSwitchAirTo3d();
            refresh();
        }
    }

    private void scheduleAttachRetries() {
        int[] delays = {350, 1100, 2300};
        for (int delayMs : delays) {
            main.postDelayed(() -> {
                if (closed || isAttached()) return;
                if (autoMode) checkAutoAttach();
                else if (enabled) refresh();
            }, delayMs);
        }
    }

    private void maybeSwitchAirTo3d() {
        if (closed || hidRequestedForSession) return;
        UsbDevice air = xrealHid.findGlasses();
        if (air == null) return;
        Display ext = findExternalDisplay();
        if (ext != null) {
            Display.Mode m = ext.getMode();
            if (m != null && m.getPhysicalWidth() >= 3800) {
                // Already in 3840x1080 Full-SBS mode
                hidRequestedForSession = true;
                return;
            }
        }
        hidRequestedForSession = true;
        xrealHid.requestFullSbs3d();
    }

    Display findExternalDisplay() {
        if (dm == null) return null;
        Display[] pres = dm.getDisplays(DisplayManager.DISPLAY_CATEGORY_PRESENTATION);
        for (Display d : pres) {
            if (d != null && d.getDisplayId() != Display.DEFAULT_DISPLAY && d.getState() != Display.STATE_OFF) {
                return d;
            }
        }
        for (Display d : dm.getDisplays()) {
            if (d != null && d.getDisplayId() != Display.DEFAULT_DISPLAY && d.getState() != Display.STATE_OFF) {
                return d;
            }
        }
        return null;
    }

    String describeStatus() {
        UsbDevice air = xrealHid.findGlasses();
        String airTag = air != null ? xrealHid.modelName(air) : null;
        Display ext = findExternalDisplay();
        if (ext == null) {
            if (airTag != null) return airTag + " USB detected — waiting for DP video (turn Samsung DeX OFF)";
            return "XR Glasses: Not detected (turn Samsung DeX OFF & plug in USB-C)";
        }
        Display.Mode m = ext.getMode();
        int w = m != null ? m.getPhysicalWidth() : 0;
        int h = m != null ? m.getPhysicalHeight() : 0;
        String hidNote = xrealHid.getLastStatus();
        String suffix = (hidNote != null && !hidNote.isEmpty()) ? " · " + hidNote : "";
        if (lastError != null && !lastError.isEmpty()) suffix += " · ERR: " + lastError;
        if (isAttached()) {
            int aw = activeWidth > 0 ? activeWidth : w;
            int ah = activeHeight > 0 ? activeHeight : h;
            return (airTag != null ? airTag : "XR Direct") + " Active: " + aw + "x" + ah
                    + (aw >= 3800 ? " (Full-SBS)" : "") + suffix;
        }
        boolean inPres = false;
        if (dm != null) {
            for (Display pd : dm.getDisplays(DisplayManager.DISPLAY_CATEGORY_PRESENTATION)) {
                if (pd != null && pd.getDisplayId() == ext.getDisplayId()) { inPres = true; break; }
            }
        }
        return (airTag != null ? airTag : "XR Glasses") + " Ready: " + w + "x" + h
                + " [id=" + ext.getDisplayId() + ", pres=" + (inPres ? "Y" : "N") + "]" + suffix;
    }

    void refresh() {
        if (closed) return;
        if (!enabled) {
            detach();
            notifyStateChanged();
            return;
        }
        Display ext = findExternalDisplay();
        if (ext == null) {
            detach();
            notifyStateChanged();
            return;
        }
        if (presentation != null && presentation.isShowing() && activeDisplayId == ext.getDisplayId()) {
            presentation.applyPreferredMode(ext);
            presentation.applySurfaceFixedSize(ext);
            updatePhoneBackdrop();
            notifyStateChanged();
            return;
        }
        detach();
        try {
            lastError = "";
            Display.Mode mode = ext.getMode();
            int pw = mode != null ? mode.getPhysicalWidth() : 0;
            int ph = mode != null ? mode.getPhysicalHeight() : 0;
            final XrPresentation next = new XrPresentation(activity, ext);
            next.setOnDismissListener(d -> {
                if (presentation == next) {
                    int deadId = activeDisplayId;
                    log("XR Presentation dismissed by system (displayId=" + deadId + ")");
                    if (lastError.isEmpty()) lastError = "Presentation dismissed by OS";
                    presentation = null;
                    activeDisplayId = -1;
                    activeWidth = activeHeight = 0;
                    try { TotkActivity.nativeSetExternalSurface(null, -1); } catch (Throwable ignored) {}
                    updatePhoneBackdrop();
                    notifyAttachIfChanged(false, 0, 0);
                    notifyStateChanged();
                    if (!closed && (autoMode || enabled) && dismissRetries < 4
                            && (findExternalDisplay() != null || isXrealAirConnected())) {
                        dismissRetries++;
                        main.postDelayed(() -> {
                            if (!closed && !isAttached() && (autoMode || enabled)) refresh();
                        }, 600);
                    }
                }
            });
            next.show();
            presentation = next;
            activeDisplayId = ext.getDisplayId();
            dismissRetries = 0;
            updatePhoneBackdrop();
            log("Opened fullscreen XR Presentation on display " + activeDisplayId
                    + " (" + ext.getName() + ", phys=" + pw + "x" + ph + ")");
        } catch (Throwable t) {
            Log.e(TAG, "Failed to open XR Presentation", t);
            lastError = t.getClass().getSimpleName() + (t.getMessage() != null ? ": " + t.getMessage() : "");
            log("Failed to open XR Presentation: " + lastError);
            presentation = null;
            activeDisplayId = -1;
            updatePhoneBackdrop();
        }
        notifyStateChanged();
    }

    void detach() {
        boolean wasAttached = activeDisplayId != -1 || lastNotifiedAttached;
        if (activeDisplayId != -1) {
            try { TotkActivity.nativeSetExternalSurface(null, -1); } catch (Throwable ignored) {}
        }
        if (presentation != null) {
            try { presentation.dismiss(); } catch (Throwable ignored) {}
            presentation = null;
        }
        activeDisplayId = -1;
        activeWidth = activeHeight = 0;
        updatePhoneBackdrop();
        if (wasAttached) notifyAttachIfChanged(false, 0, 0);
    }

    void close() {
        closed = true;
        if (dm != null) {
            try { dm.unregisterDisplayListener(this); } catch (Throwable ignored) {}
        }
        detach();
        xrealHid.close();
    }

    private void updatePhoneBackdrop() {
        main.post(() -> {
            if (activity.isFinishing() || activity.isDestroyed()) return;
            View decor = activity.getWindow() != null ? activity.getWindow().getDecorView() : null;
            if (!(decor instanceof ViewGroup)) return;
            ViewGroup vg = (ViewGroup) decor;
            boolean show = isAttached();
            if (show) {
                if (phoneBackdrop == null) {
                    phoneBackdrop = new FrameLayout(activity);
                    phoneBackdrop.setBackgroundColor(0xFF06080C);
                    phoneBackdrop.setClickable(false);
                    phoneBackdrop.setFocusable(false);

                    phoneBackdropLabel = new TextView(activity);
                    phoneBackdropLabel.setTextColor(0x8881D4FA);
                    phoneBackdropLabel.setTextSize(12f);
                    phoneBackdropLabel.setTypeface(Typeface.DEFAULT_BOLD);
                    phoneBackdropLabel.setGravity(Gravity.CENTER);
                    FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(
                            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                    lp.gravity = Gravity.TOP | Gravity.CENTER_HORIZONTAL;
                    lp.topMargin = Math.round(14 * activity.getResources().getDisplayMetrics().density);
                    phoneBackdrop.addView(phoneBackdropLabel, lp);
                }
                if (phoneBackdropLabel != null) {
                    String res = (activeWidth > 0 && activeHeight > 0) ? (activeWidth + "x" + activeHeight) : "XR";
                    phoneBackdropLabel.setText("XR Glasses Active (" + res + ") — Phone Touch Pad");
                }
                if (phoneBackdrop.getParent() == null) {
                    vg.addView(phoneBackdrop, 0, new FrameLayout.LayoutParams(
                            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
                }
                phoneBackdrop.setVisibility(View.VISIBLE);
            } else if (phoneBackdrop != null) {
                phoneBackdrop.setVisibility(View.GONE);
            }
        });
    }

    private void notifyStateChanged() {
        if (listener != null) main.post(listener::onXrStateChanged);
    }

    private void notifyAttachIfChanged(boolean attached, int w, int h) {
        if (attached == lastNotifiedAttached && w == lastNotifiedW && h == lastNotifiedH) return;
        lastNotifiedAttached = attached;
        lastNotifiedW = w;
        lastNotifiedH = h;
        final boolean isAir = isXrealAirConnected();
        if (listener != null) main.post(() -> listener.onXrAttachChanged(attached, w, h, isAir));
    }

    @Override public void onDisplayAdded(int displayId) {
        if (closed || displayId == Display.DEFAULT_DISPLAY) return;
        log("onDisplayAdded id=" + displayId + " auto=" + autoMode + " enabled=" + enabled);
        dismissRetries = 0;
        if (autoMode) {
            enabled = true;
            maybeSwitchAirTo3d();
            scheduleAttachRetries();
        } else if (enabled) {
            scheduleAttachRetries();
        } else {
            notifyStateChanged();
        }
    }

    @Override public void onDisplayRemoved(int displayId) {
        log("onDisplayRemoved id=" + displayId + " active=" + activeDisplayId);
        if (displayId == activeDisplayId) {
            detach();
        }
        // Only clear session state if BOTH the DP display AND the XREAL USB device are gone
        // (avoids clearing enabled during a live 2D <-> 3D DisplayPort re-enumeration).
        main.postDelayed(() -> {
            if (!closed && findExternalDisplay() == null && !isXrealAirConnected()) {
                hidRequestedForSession = false;
                if (autoMode) enabled = false;
                notifyStateChanged();
            }
        }, 3500);
        notifyStateChanged();
    }

    @Override public void onDisplayChanged(int displayId) {
        if (closed || displayId == Display.DEFAULT_DISPLAY) return;
        Display ext = findExternalDisplay();
        if (displayId == activeDisplayId && presentation != null && presentation.isShowing() && ext != null) {
            presentation.applyPreferredMode(ext);
            presentation.applySurfaceFixedSize(ext);
            Display.Mode m = ext.getMode();
            if (m != null && m.getPhysicalWidth() > 0) {
                int pw = m.getPhysicalWidth(), ph = m.getPhysicalHeight();
                if (pw != activeWidth || ph != activeHeight) {
                    log("onDisplayChanged id=" + displayId + " mode=" + pw + "x" + ph);
                    activeWidth = pw;
                    activeHeight = ph;
                    updatePhoneBackdrop();
                    notifyAttachIfChanged(true, activeWidth, activeHeight);
                }
            }
        } else if ((autoMode || enabled) && !isAttached() && ext != null) {
            scheduleAttachRetries();
        }
        notifyStateChanged();
    }

    private final class XrPresentation extends Presentation implements SurfaceHolder.Callback {
        private final Display targetDisplay;
        private SurfaceView surfaceView;

        XrPresentation(Context outerContext, Display display) {
            super(outerContext, display, android.R.style.Theme_Black_NoTitleBar_Fullscreen);
            this.targetDisplay = display;
        }

        @Override protected void onCreate(Bundle savedInstanceState) {
            super.onCreate(savedInstanceState);
            requestWindowFeature(Window.FEATURE_NO_TITLE);
            Window win = getWindow();
            if (win != null) {
                win.setBackgroundDrawable(new ColorDrawable(Color.BLACK));
                win.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN
                        | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS);
                win.setLayout(WindowManager.LayoutParams.MATCH_PARENT, WindowManager.LayoutParams.MATCH_PARENT);
                WindowManager.LayoutParams lp = win.getAttributes();
                lp.width = WindowManager.LayoutParams.MATCH_PARENT;
                lp.height = WindowManager.LayoutParams.MATCH_PARENT;
                lp.x = 0;
                lp.y = 0;
                lp.gravity = Gravity.TOP | Gravity.START;
                if (Build.VERSION.SDK_INT >= 30) {
                    lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
                } else if (Build.VERSION.SDK_INT >= 28) {
                    lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
                }
                win.setAttributes(lp);
                if (Build.VERSION.SDK_INT >= 30) {
                    win.setDecorFitsSystemWindows(false);
                }
            }

            FrameLayout root = new FrameLayout(getContext());
            root.setBackgroundColor(Color.BLACK);
            root.setFitsSystemWindows(false);

            surfaceView = new SurfaceView(getContext());
            surfaceView.setFitsSystemWindows(false);
            surfaceView.getHolder().addCallback(this);
            applySurfaceFixedSize(targetDisplay);

            root.addView(surfaceView, new FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
            setContentView(root);

            if (win != null && Build.VERSION.SDK_INT >= 30) {
                View decor = win.getDecorView();
                decor.post(() -> {
                    WindowInsetsController ctrl = decor.getWindowInsetsController();
                    if (ctrl != null) {
                        ctrl.hide(WindowInsets.Type.systemBars());
                        ctrl.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                    }
                });
            }
        }

        void applySurfaceFixedSize(Display d) {
            if (surfaceView == null || d == null) return;
            Display.Mode m = d.getMode();
            if (m != null && m.getPhysicalWidth() > 0 && m.getPhysicalHeight() > 0) {
                surfaceView.getHolder().setFixedSize(m.getPhysicalWidth(), m.getPhysicalHeight());
            }
        }

        void applyPreferredMode(Display d) {
            if (getWindow() == null || d == null) return;
            Display.Mode cur = d.getMode();
            if (cur != null && cur.getPhysicalWidth() >= 3800) return;
            Display.Mode best3840 = null;
            for (Display.Mode m : d.getSupportedModes()) {
                int w = m.getPhysicalWidth(), h = m.getPhysicalHeight();
                if (w >= 3800 && h >= 1000 && w >= h * 3) {
                    if (best3840 == null || m.getRefreshRate() > best3840.getRefreshRate()) best3840 = m;
                }
            }
            if (best3840 != null) {
                WindowManager.LayoutParams lp = getWindow().getAttributes();
                if (lp.preferredDisplayModeId != best3840.getModeId()) {
                    lp.preferredDisplayModeId = best3840.getModeId();
                    getWindow().setAttributes(lp);
                    log("XR Presentation requested 3840x1080 modeId=" + best3840.getModeId());
                }
            }
        }

        @Override public void surfaceCreated(SurfaceHolder holder) {
            if (holder == null || holder.getSurface() == null || !holder.getSurface().isValid()) return;
            applySurfaceFixedSize(targetDisplay);
            Display.Mode m = targetDisplay.getMode();
            activeWidth = m != null ? m.getPhysicalWidth() : 0;
            activeHeight = m != null ? m.getPhysicalHeight() : 0;
            try {
                TotkActivity.nativeSetExternalSurface(holder.getSurface(), targetDisplay.getDisplayId());
                log("Attached Vulkan presenter to XR surface (display=" + targetDisplay.getDisplayId()
                        + ", phys=" + activeWidth + "x" + activeHeight + ")");
            } catch (Throwable t) {
                Log.e(TAG, "nativeSetExternalSurface failed", t);
            }
            updatePhoneBackdrop();
            notifyAttachIfChanged(true, activeWidth, activeHeight);
            notifyStateChanged();
        }

        @Override public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
            if (holder == null || holder.getSurface() == null || !holder.getSurface().isValid()) return;
            activeWidth = width;
            activeHeight = height;
            try {
                TotkActivity.nativeSetExternalSurface(holder.getSurface(), targetDisplay.getDisplayId());
                log("XR surfaceChanged: " + width + "x" + height + " (display=" + targetDisplay.getDisplayId() + ")");
            } catch (Throwable t) {
                Log.e(TAG, "nativeSetExternalSurface resize failed", t);
            }
            updatePhoneBackdrop();
            notifyAttachIfChanged(true, activeWidth, activeHeight);
            notifyStateChanged();
        }

        @Override public void surfaceDestroyed(SurfaceHolder holder) {
            activeWidth = activeHeight = 0;
            try {
                TotkActivity.nativeSetExternalSurface(null, -1);
                log("Detached XR surface; restored phone display");
            } catch (Throwable ignored) {}
            updatePhoneBackdrop();
            notifyAttachIfChanged(false, 0, 0);
            notifyStateChanged();
        }
    }
}
