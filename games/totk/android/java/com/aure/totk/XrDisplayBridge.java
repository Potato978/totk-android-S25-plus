package com.aure.totk;

import android.app.Activity;
import android.app.Presentation;
import android.content.Context;
import android.graphics.Color;
import android.hardware.display.DisplayManager;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Display;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.FrameLayout;

/**
 * Hooks the game's Vulkan presenter directly into external XR glasses (XREAL Air 2 / One)
 * via Android's Presentation API — completely bypassing Samsung DeX.
 * Keeps the phone screen free in 2D for touch controls and the live 3D Settings menu.
 */
final class XrDisplayBridge implements DisplayManager.DisplayListener {
    private static final String TAG = "TotkXrDisplay";

    private final Activity activity;
    private final DisplayManager dm;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Runnable onStateChanged;

    private boolean enabled;
    private XrPresentation presentation;
    private int activeDisplayId = -1;
    private int activeWidth, activeHeight;
    private boolean closed;

    XrDisplayBridge(Activity activity, Runnable onStateChanged) {
        this.activity = activity;
        this.onStateChanged = onStateChanged;
        this.dm = (DisplayManager) activity.getSystemService(Context.DISPLAY_SERVICE);
        if (dm != null) dm.registerDisplayListener(this, main);
    }

    boolean isEnabled() { return enabled; }
    boolean isAttached() { return presentation != null && presentation.isShowing() && activeDisplayId > 0; }
    int getActiveWidth() { return activeWidth; }
    int getActiveHeight() { return activeHeight; }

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
        Display ext = findExternalDisplay();
        if (ext == null) return "XR Glasses: Not detected (turn Samsung DeX OFF & plug in USB-C)";
        Display.Mode m = ext.getMode();
        int w = m != null ? m.getPhysicalWidth() : 0;
        int h = m != null ? m.getPhysicalHeight() : 0;
        if (isAttached()) {
            return "XR Direct Active: " + (activeWidth > 0 ? activeWidth : w) + "x"
                    + (activeHeight > 0 ? activeHeight : h) + " (" + ext.getName() + ")";
        }
        return "XR Glasses Ready: " + w + "x" + h + " (" + ext.getName() + ")";
    }

    void setEnabled(boolean enable) {
        if (closed) return;
        this.enabled = enable;
        refresh();
    }

    void refresh() {
        if (closed) return;
        if (!enabled) {
            detach();
            notifyChanged();
            return;
        }
        Display ext = findExternalDisplay();
        if (ext == null) {
            detach();
            notifyChanged();
            return;
        }
        if (presentation != null && presentation.isShowing() && activeDisplayId == ext.getDisplayId()) {
            presentation.applyPreferredMode(ext);
            notifyChanged();
            return;
        }
        detach();
        try {
            presentation = new XrPresentation(activity, ext);
            presentation.show();
            activeDisplayId = ext.getDisplayId();
            Log.i(TAG, "Opened direct XR Presentation on display " + activeDisplayId + " (" + ext.getName() + ")");
        } catch (Throwable t) {
            Log.e(TAG, "Failed to open XR Presentation", t);
            presentation = null;
            activeDisplayId = -1;
        }
        notifyChanged();
    }

    void detach() {
        if (activeDisplayId != -1) {
            try { TotkActivity.nativeSetExternalSurface(null, -1); } catch (Throwable ignored) {}
        }
        if (presentation != null) {
            try { presentation.dismiss(); } catch (Throwable ignored) {}
            presentation = null;
        }
        activeDisplayId = -1;
        activeWidth = activeHeight = 0;
    }

    void close() {
        closed = true;
        if (dm != null) {
            try { dm.unregisterDisplayListener(this); } catch (Throwable ignored) {}
        }
        detach();
    }

    private void notifyChanged() {
        if (onStateChanged != null) main.post(onStateChanged);
    }

    @Override public void onDisplayAdded(int displayId) {
        if (enabled && displayId != Display.DEFAULT_DISPLAY) refresh();
        else notifyChanged();
    }

    @Override public void onDisplayRemoved(int displayId) {
        if (displayId == activeDisplayId) {
            detach();
        }
        notifyChanged();
    }

    @Override public void onDisplayChanged(int displayId) {
        if (displayId == activeDisplayId && presentation != null) {
            Display ext = findExternalDisplay();
            if (ext != null) presentation.applyPreferredMode(ext);
        }
        notifyChanged();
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
                getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON
                        | WindowManager.LayoutParams.FLAG_FULLSCREEN
                        | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS);
                applyPreferredMode(targetDisplay);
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
            notifyChanged();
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
            notifyChanged();
        }

        @Override public void surfaceDestroyed(SurfaceHolder holder) {
            activeWidth = activeHeight = 0;
            try {
                TotkActivity.nativeSetExternalSurface(null, -1);
                Log.i(TAG, "Detached XR surface; restored phone display");
            } catch (Throwable ignored) {}
            notifyChanged();
        }
    }
}
