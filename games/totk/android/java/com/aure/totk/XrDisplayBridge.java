package com.aure.totk;

import android.app.Activity;
import android.app.Presentation;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.Typeface;
import android.hardware.display.DisplayManager;
import android.hardware.usb.UsbDevice;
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
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.TextView;

/**
 * Hooks the game's Vulkan presenter directly into external XR glasses (XREAL Air 2 / One)
 * via Android's Presentation API — completely bypassing Samsung DeX and requiring NO Shizuku.
 *
 * Glasses display: pure 3D game output (no touch controls or overlays).
 * Phone screen: dark OLED-friendly touch controller pad with TouchOverlay joysticks + 3D menu pill.
 * Auto mode: detects XREAL Air / Air 2 on plug-in, switches hardware to 3840x1080 Full-SBS via USB HID,
 * attaches Presentation, and switches TotK to Full-SBS; restores 2D on phone when unplugged.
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
    private FrameLayout phoneBackdrop;
    private TextView phoneBackdropLabel;
    private boolean closed;
    private String lastError = "";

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
        main.postDelayed(this::checkAutoAttach, 400);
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
            checkAutoAttach();
        }
        notifyStateChanged();
    }

    void onActivityResumed() {
        if (closed) return;
        if ((autoMode || enabled) && !isAttached()) {
            main.postDelayed(() -> {
                if (closed || isAttached()) return;
                if (autoMode) checkAutoAttach();
                else if (enabled) refresh();
            }, 250);
        }
    }

    void setEnabled(boolean enable) {
        if (closed) return;
        this.enabled = enable;
        this.lastError = "";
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
            updatePhoneBackdrop();
            notifyStateChanged();
            return;
        }
        detach();
        try {
            lastError = "";
            final XrPresentation next = new XrPresentation(activity, ext);
            next.setOnDismissListener(d -> {
                if (presentation == next) {
                    Log.w(TAG, "XR Presentation dismissed by system (displayId=" + activeDisplayId + ")");
                    if (lastError.isEmpty()) lastError = "Presentation dismissed by OS";
                    presentation = null;
                    activeDisplayId = -1;
                    activeWidth = activeHeight = 0;
                    updatePhoneBackdrop();
                    notifyAttachIfChanged(false, 0, 0);
                    notifyStateChanged();
                }
            });
            next.show();
            presentation = next;
            activeDisplayId = ext.getDisplayId();
            updatePhoneBackdrop();
            Log.i(TAG, "Opened direct XR Presentation on display " + activeDisplayId + " (" + ext.getName() + ")");
        } catch (Throwable t) {
            Log.e(TAG, "Failed to open XR Presentation", t);
            lastError = t.getClass().getSimpleName() + (t.getMessage() != null ? ": " + t.getMessage() : "");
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
                    // Add at index 0 so Sbs3dOverlay's 3D pill and TouchOverlay's panel stay above it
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
        if (autoMode) {
            enabled = true;
            maybeSwitchAirTo3d();
            refresh();
        } else if (enabled) {
            refresh();
        } else {
            notifyStateChanged();
        }
    }

    @Override public void onDisplayRemoved(int displayId) {
        if (displayId == activeDisplayId) {
            detach();
        }
        // Only clear session state if no external display remains (not during DP 2D->3D re-enumeration)
        main.postDelayed(() -> {
            if (!closed && findExternalDisplay() == null) {
                hidRequestedForSession = false;
                if (autoMode) enabled = false;
                notifyStateChanged();
            }
        }, 1200);
        notifyStateChanged();
    }

    @Override public void onDisplayChanged(int displayId) {
        if (displayId == activeDisplayId && presentation != null) {
            Display ext = findExternalDisplay();
            if (ext != null) {
                presentation.applyPreferredMode(ext);
                Display.Mode m = ext.getMode();
                if (m != null && m.getPhysicalWidth() > 0) {
                    activeWidth = m.getPhysicalWidth();
                    activeHeight = m.getPhysicalHeight();
                    updatePhoneBackdrop();
                    notifyAttachIfChanged(true, activeWidth, activeHeight);
                }
            }
        }
        notifyStateChanged();
    }

    private final class XrPresentation extends Presentation implements SurfaceHolder.Callback {
        private final Display targetDisplay;

        XrPresentation(Context outerContext, Display display) {
            super(outerContext, display);
            this.targetDisplay = display;
        }

        @Override protected void onCreate(Bundle savedInstanceState) {
            super.onCreate(savedInstanceState);
            if (getWindow() != null) {
                getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
            }
            FrameLayout root = new FrameLayout(getContext());
            root.setBackgroundColor(Color.BLACK);
            SurfaceView sv = new SurfaceView(getContext());
            sv.getHolder().addCallback(this);
            root.addView(sv, new FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
            setContentView(root);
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
                    Log.i(TAG, "XR Presentation requested 3840x1080 modeId=" + best3840.getModeId());
                }
            }
        }

        @Override public void surfaceCreated(SurfaceHolder holder) {
            if (holder == null || holder.getSurface() == null || !holder.getSurface().isValid()) return;
            Display.Mode m = targetDisplay.getMode();
            activeWidth = m != null ? m.getPhysicalWidth() : 0;
            activeHeight = m != null ? m.getPhysicalHeight() : 0;
            try {
                TotkActivity.nativeSetExternalSurface(holder.getSurface(), targetDisplay.getDisplayId());
                Log.i(TAG, "Attached Vulkan presenter directly to XR surface (" + activeWidth + "x" + activeHeight + ")");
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
                Log.i(TAG, "XR surface resized to " + width + "x" + height);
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
                Log.i(TAG, "Detached XR surface; restored phone display");
            } catch (Throwable ignored) {}
            updatePhoneBackdrop();
            notifyAttachIfChanged(false, 0, 0);
            notifyStateChanged();
        }
    }
}
