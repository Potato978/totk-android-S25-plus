package com.aure.totk;

import android.app.GameManager;
import android.app.GameState;
import android.app.NativeActivity;
import android.media.AudioManager;
import android.content.Intent;
import android.content.res.Configuration;
import android.os.Build;
import android.os.Bundle;
import android.util.Log;
import android.view.AttachedSurfaceControl;
import android.view.Display;
import android.view.KeyEvent;
import android.view.View;
import android.view.WindowManager;
import com.aure.totk.companion.AssetStore;
import com.aure.totk.companion.CompanionNative;
import com.aure.totk.companion.DisplayClass;
import com.aure.totk.companion.PresentationController;
import com.aure.totk.setup.BootProgress;
import com.aure.totk.setup.SetupActivity;   // compile-time constants only: the game process never loads setup classes
import com.aure.totk.setup.SaveMirror;
import java.nio.charset.StandardCharsets;

/** The game remains a NativeActivity with a Java startup indicator and optional external display UI.
 * SetupActivity (process ":setup") starts it once install.json is playable; the game process never loads the setup library. */
public final class TotkActivity extends NativeActivity {
    private PresentationController companion;
    private BootProgress bootProgress;
    /** Copies the saves to the player's save folder after each in-game save (null when no folder is set). */
    private SaveMirror.Watcher saves;
    private TouchOverlay touchOverlay;
    private Sbs3dOverlay sbs3dOverlay;
    private XrDisplayBridge xrBridge;
    private boolean sbsThumbLDown, sbsThumbRDown;
    private boolean vmaL1Down, vmaR1Down, vmaSelectDown;
    private final java.util.concurrent.atomic.AtomicBoolean vmaFlushing = new java.util.concurrent.atomic.AtomicBoolean(false);
    private GameDisplaySleep displaySleep;
    private boolean displayPaused, pauseSavesFlushed;
    private volatile boolean callPaused;
    private AudioManager audioManager;
    private Object callModeListener;
    private AttachedSurfaceControl presentRoot;
    private AttachedSurfaceControl.OnBufferTransformHintChangedListener presentHintListener;
    private long presentEpoch;
    private boolean displayMoveRequested;
    private static boolean updateChecked;
    private boolean updateOpen, exitNoticeOpen, bootReady;
    private final ExitNotice exitNotice = new ExitNotice();
    private String updateVersion;
    private void showUpdate() {
        if (!resumed || displayPaused || !bootReady || updateVersion == null || updateOpen || exitNoticeOpen || isFinishing()) return;
        String version = updateVersion;
        updateVersion = null;
        updateOpen = true;
        // Explicitly pause on both single- and dual-screen devices, independent of window focus.
        nativeGameFocus(false, true);
        com.aure.totk.setup.UpdatePrompt.show(this, version, now -> {
            updateOpen = false;
            if (now) {
                try {
                    startActivity(new Intent().setClassName(this, "com.aure.totk.setup.UpdateEntryActivity")
                            .setAction(Intent.ACTION_VIEW));
                } catch (RuntimeException failed) { Log.w("TotkGame", "Could not open the update menu", failed); }
            }
            boolean single = PresentationController.secondScreen(this, getDisplay()) == DisplayClass.NONE;
            nativeGameFocus(hasWindowFocus() && !callPaused, single || callPaused);
            checkExitNotice();
        });
    }
    private static native void nativePresentTransformHint(long epoch, int hint);
    private static native void nativeTextInputDone(long serial, byte[] utf8);
    private static native void nativeGameFocus(boolean focused, boolean singleDisplay);
    private static native void nativeGameInputFocus(boolean top);
    private static native void nativeGameDisplayPaused(boolean paused);
    private static native boolean nativeGameDisplayPauseEnabled();
    /** UI-thread policy log: awake=0, pause-applied=1, external skip=2, opt-out=3, unknown-retained=4. */
    static native void nativeGameDisplayDecision(int owner, int external, int decision);
    private static native String nativeBootProgress(long[] counts);
    static native void nativeTouchButton(long mask, boolean down);
    static native void nativeTouchStick(int stick, float x, float y);
    static native void nativeSetSbs3d(int mode, float depthPct, float convPct, int engine, int flags);
    static native void nativeGetSbs3d(float[] out);
    static native void nativeFlushVmaMaps(long[] out);
    static native void nativeSetExternalSurface(android.view.Surface surface, int displayId);
    private boolean keepRunningUnfocused() {
        try {
            java.io.File env = new java.io.File(getFilesDir(), "game/totk.env");
            if (env.isFile()) {
                for (String raw : java.nio.file.Files.readAllLines(env.toPath(), StandardCharsets.UTF_8)) {
                    String line = raw.trim();
                    if (line.isEmpty() || line.startsWith("#")) continue;
                    int eq = line.indexOf('=');
                    if (eq > 0 && "TOTK_KEEP_RUNNING_UNFOCUSED".equals(line.substring(0, eq).trim())) {
                        return !"0".equals(line.substring(eq + 1).trim());
                    }
                }
            }
        } catch (Throwable ignored) {}
        return !"0".equals(System.getenv("TOTK_KEEP_RUNNING_UNFOCUSED"));
    }
    private boolean callGuardEnabled() {
        try {
            java.io.File env = new java.io.File(getFilesDir(), "game/totk.env");
            if (env.isFile()) {
                for (String raw : java.nio.file.Files.readAllLines(env.toPath(), StandardCharsets.UTF_8)) {
                    String line = raw.trim();
                    if (line.isEmpty() || line.startsWith("#")) continue;
                    int eq = line.indexOf('=');
                    if (eq > 0 && "TOTK_CALL_GUARD".equals(line.substring(0, eq).trim())) {
                        return !"0".equals(line.substring(eq + 1).trim());
                    }
                }
            }
        } catch (Throwable ignored) {}
        return !"0".equals(System.getenv("TOTK_CALL_GUARD"));
    }
    private void onAudioModeChanged(int mode) {
        boolean inCall = callGuardEnabled() && (mode == AudioManager.MODE_RINGTONE || mode == AudioManager.MODE_IN_CALL);
        if (inCall == callPaused) return;
        callPaused = inCall;
        if (inCall) {
            Log.i("TotkGame", "Phone call active (mode=" + mode + "): pausing game and flushing saves");
            nativeGameFocus(false, true);
            GameHold.updatePause();
            GameFeedback f = feedback;
            if (f != null) f.pause();
            if (saves != null) saves.flush();
        } else {
            Log.i("TotkGame", "Phone call ended (mode=" + mode + "): restoring focus/resume");
            if (resumed && !displayPaused && !updateOpen && !exitNoticeOpen) {
                try { getWindow().getDecorView().requestFocus(); } catch (Throwable ignored) {}
                if (keepRunningUnfocused() || hasWindowFocus()) {
                    nativeGameFocus(true, false);
                    GameHold.updatePause();
                }
                GameFeedback f = feedback;
                if (f != null) f.resume();
            }
        }
    }
    private void registerCallGuard() {
        if (Build.VERSION.SDK_INT < 31) return;
        try {
            audioManager = getSystemService(AudioManager.class);
            if (audioManager == null) return;
            AudioManager.OnModeChangedListener listener = this::onAudioModeChanged;
            callModeListener = listener;
            audioManager.addOnModeChangedListener(getMainExecutor(), listener);
            onAudioModeChanged(audioManager.getMode());
        } catch (Throwable t) { Log.w("TotkGame", "Call guard unavailable", t); }
    }
    private void unregisterCallGuard() {
        if (Build.VERSION.SDK_INT < 31 || audioManager == null || callModeListener == null) return;
        try { audioManager.removeOnModeChangedListener((AudioManager.OnModeChangedListener) callModeListener); } catch (Throwable ignored) {}
        callModeListener = null;
    }
    private void mirrorLogToExternal() {
        try {
            java.io.File src = new java.io.File(getFilesDir(), "game/totk.log");
            java.io.File ext = getExternalFilesDir(null);
            if (!src.isFile() || ext == null) return;
            java.io.File dst = new java.io.File(ext, "totk-last.log");
            try (java.io.FileInputStream in = new java.io.FileInputStream(src);
                 java.io.FileOutputStream out = new java.io.FileOutputStream(dst)) {
                byte[] buf = new byte[16384]; int n;
                while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            }
        } catch (Throwable ignored) {}
    }
    private final Runnable gameBoosterKeepalive = new Runnable() {
        @Override public void run() {
            if (!resumed || isFinishing() || isDestroyed()) return;
            if (!displayPaused && !callPaused) setAndroidGameState(true);
            getWindow().getDecorView().postDelayed(this, 25000L);
        }
    };
    private void startGameBoosterKeepalive() {
        try {
            android.view.View decor = getWindow().getDecorView();
            decor.removeCallbacks(gameBoosterKeepalive);
            decor.postDelayed(gameBoosterKeepalive, 25000L);
        } catch (Throwable ignored) {}
    }
    private void stopGameBoosterKeepalive() {
        try {
            getWindow().getDecorView().removeCallbacks(gameBoosterKeepalive);
        } catch (Throwable ignored) {}
    }
    private void setAndroidGameState(boolean active) {
        if (Build.VERSION.SDK_INT < 33) return;
        try {
            GameManager gm = getSystemService(GameManager.class);
            if (gm != null) gm.setGameState(new GameState(false,
                active ? GameState.MODE_GAMEPLAY_UNINTERRUPTIBLE : GameState.MODE_NONE));
        } catch (RuntimeException ignored) {}
    }

    /** runtime/frontend_android.c, on this (the UI) thread: the game asks for text (nn::swkbd). TextEntry answers exactly
     * once: the UTF-8 text, or null when the player cancelled. */
    public void showTextInput(long serial, String prompt, String initial, int maxUnits, int minUnits, boolean secure,
                              boolean digitsOnly, int disabled) {
        TextEntry.show(this, prompt, initial, new TextRules(maxUnits, minUnits, digitsOnly, disabled), secure,
                text -> nativeTextInputDone(serial, text == null ? null : text.getBytes(StandardCharsets.UTF_8)));
    }

    /** runtime/game_error.h, on the failing native thread just before the process aborts (Vulkan device lost): open the
     * menu (process ":setup", which survives this one) with the reason instead of leaving the player on the home screen. */
    public void showGameError(String reason) {
        try {
            startActivity(new Intent().setClassName(this, "com.aure.totk.setup.SetupActivity")
                    .putExtra(SetupActivity.EXTRA_GAME_ERROR, reason));
        } catch (RuntimeException failed) {
            Log.w("TotkGame", "could not open the menu for a game error", failed);
        }
    }

    /** The game's rumble and six-axis sensor (runtime/feedback_android.c); null when the game was given neither. */
    private volatile GameFeedback feedback;
    private boolean resumed;
    static native void nativeMotion(float ax, float ay, float az, float gx, float gy, float gz);
    static native void nativeMotionLive(boolean on, String source);
    private static native int nativeFeedbackEnabled();
    /** start_game (UI thread, before the game starts): GameFeedback.RUMBLE | MOTION this device can drive now. */
    public int feedbackHardware() { return GameFeedback.hardware(this); }
    /** The native rumble thread: amplitude 0..255 per side. */
    public void rumble(int left, int right) {
        GameFeedback f = feedback;
        if (f != null) f.rumble(left, right);
    }

    private float frameRateHint;
    /** Native UI thread, on each window/display lifecycle update. This is an app-local refresh request.
     * -1 selects the highest advertised rate, including fractional Hz.
     * Integer requests retain the 0.01 Hz matching tolerance; 0 means no validated override. */
    public float selectFrameRateHint(int hz) {
        try {
            return rememberFrameRateHint(queryFrameRateHint(hz));
        } catch (RuntimeException unavailable) {
            // JNI withdraws the native vote too; do not retain authority from the previous display.
            rememberFrameRateHint(0);
            throw unavailable;
        }
    }
    private float queryFrameRateHint(int hz) {
        Display display = getWindow().getDecorView().getDisplay();
        float highest = 0;
        if ((hz > 0 || hz == -1) && display != null) {
            for (Display.Mode mode : display.getSupportedModes()) {
                float rate = mode.getRefreshRate();
                if (!Float.isFinite(rate) || rate <= 0) continue;
                if (hz == -1) highest = Math.max(highest, rate);
                else if (Math.abs((double)rate - hz) <= 0.01) return hz;
            }
        }
        if (highest > 0) return highest;
        Log.w("TotkPerf", "TOTK_FRAME_RATE_HINT_HZ=" + (hz == -1 ? "max" : hz) + " refused: "
                + (display == null ? "window has no display" : "not advertised by window display " + display.getDisplayId())
                + "; retaining existing policy");
        return 0;
    }
    private float rememberFrameRateHint(float hz) {
        frameRateHint = hz;
        applyFrameRateHint();
        return hz;
    }
    private void applyFrameRateHint() {
        // NativeActivity's window and the native window/AHB child need consistent, persistent votes.
        // Do not sample the current (possibly idle-throttled) refresh rate or manufacture touch events.
        float hz = resumed && !displayPaused ? frameRateHint : 0;
        WindowManager.LayoutParams attributes = getWindow().getAttributes();
        if (attributes.preferredRefreshRate == hz) return;
        attributes.preferredRefreshRate = hz;
        getWindow().setAttributes(attributes);
    }

    /** Native UI thread only, after its explicit parent transaction succeeded.
     * API <=34 can crash in getBufferTransformHint before a root surface exists.
     * The bridge's successful buildReparentTransaction is our readiness gate. */
    public void updatePresentPrerotate(long epoch) {
        if (epoch != 0 && presentRoot != null && presentEpoch == epoch) return;
        if (presentRoot != null && presentHintListener != null) {
            presentRoot.removeOnBufferTransformHintChangedListener(presentHintListener);
        }
        presentRoot = null; presentHintListener = null; presentEpoch = 0;
        if (epoch == 0) return;
        if (Build.VERSION.SDK_INT < 32) {
            Log.w("TotkPresent", "Pre-rotation unavailable: buffer transform hint requires API32");
            nativePresentTransformHint(epoch, -1); return;
        }
        View decor = getWindow().getDecorView();
        AttachedSurfaceControl root = decor.isAttachedToWindow() ? decor.getRootSurfaceControl() : null;
        if (root == null) {
            Log.w("TotkPresent", "Pre-rotation deferred: no attached root");
            nativePresentTransformHint(epoch, -1); return;
        }
        presentRoot = root; presentEpoch = epoch;
        presentHintListener = hint -> {
            if (presentRoot == root && presentEpoch == epoch) nativePresentTransformHint(epoch, hint);
        };
        try {
            root.addOnBufferTransformHintChangedListener(presentHintListener);
            nativePresentTransformHint(epoch, root.getBufferTransformHint());
        } catch (RuntimeException unavailable) {
            Log.w("TotkPresent", "Pre-rotation hint unavailable; retaining identity", unavailable);
            root.removeOnBufferTransformHintChangedListener(presentHintListener);
            presentRoot = null; presentHintListener = null; presentEpoch = 0;
            nativePresentTransformHint(epoch, -1);
        }
    }
    /** Native-only session proof/events; START and PAUSE enqueue without IO or waits. */
    public static void gameSessionEvent(int event, byte[] log, byte[] data) { ExitNotice.nativeEvent(event, log, data); }
    /** Called once by the first live native configuration, not from a library constructor. */
    public boolean consumeModsVanillaOnce() {
        boolean vanilla = getIntent().getBooleanExtra("com.aure.totk.MODS_VANILLA_ONCE", false);
        getIntent().removeExtra("com.aure.totk.MODS_VANILLA_ONCE");
        return vanilla;
    }
    @Override protected void onCreate(Bundle state) {
        ExitNotice.attach(this);
        super.onCreate(state);
        // NativeActivity synchronously loads totk.env in ANativeActivity_onCreate.
        // Query only after super, before constructing a controller or display listener.
        // The companion art is generated on the device by the optional setup stage; without it the companion stays off.
        if (CompanionNative.isEnabled() && AssetStore.available(this)) companion = new PresentationController(this, new CompanionNative());
        bootProgress = new BootProgress(this, TotkActivity::nativeBootProgress, () -> {
            bootReady = true;
            // Startup popup first, then an already pending update, then the previous-session notice.
            showUpdate();
            checkExitNotice();
        });
        GameHold.initialize(); // CompanionNative above has associated libtotk with this JVM; never called by an empty service.
        saves = SaveMirror.Watcher.start(this);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        int given = nativeFeedbackEnabled();   // what start_game gave the game (TOTK_RUMBLE / TOTK_GYRO and the hardware)
        if (!isFinishing()) feedback = new GameFeedback(this, given);
        if (!isFinishing()) { try { touchOverlay = new TouchOverlay(this); } catch (Throwable t) { Log.e("TotkGame", "TouchOverlay init failed", t); } }
        if (!isFinishing()) {
            try {
                xrBridge = new XrDisplayBridge(this, new XrDisplayBridge.Listener() {
                    @Override public void onXrStateChanged() {
                        if (sbs3dOverlay != null) sbs3dOverlay.onDisplayChanged();
                    }
                    @Override public void onXrAttachChanged(boolean attached, int w, int h, boolean isXrealAir) {
                        if (sbs3dOverlay != null) sbs3dOverlay.onXrAttachChanged(attached, w, h, isXrealAir);
                    }
                });
                sbs3dOverlay = new Sbs3dOverlay(this, xrBridge);
            } catch (Throwable t) { Log.e("TotkGame", "Sbs3dOverlay/XrDisplayBridge init failed", t); }
        }
        if (feedback != null) feedback.setSbsChordCallback(() -> runOnUiThread(() -> { if (sbs3dOverlay != null) sbs3dOverlay.toggleDialog(); }));
        registerCallGuard();
        if (nativeGameDisplayPauseEnabled()) displaySleep = new GameDisplaySleep(this, this::displaySleepChanged);
        if (!updateChecked) {
            updateChecked = true;
            Updates.check(this, version -> { updateVersion = version; showUpdate(); });
        }
    }
    /** A separate native facet: focus or lifecycle resume must never clear display sleep. */
    private void displaySleepChanged(boolean paused) {
        displayPaused = paused;
        nativeGameDisplayPaused(paused);
        GameHold.updatePause(); // Preserve the existing cache policy, never bypass the guest gate.
        applyFrameRateHint();
        GameFeedback f = feedback;
        if (paused) {
            if (f != null) f.pause();
            bootProgress.pause();
            exitNotice.pause();
            gameSessionEvent(1, null, null);
            flushPauseSaves();
        } else if (resumed) {
            pauseSavesFlushed = false;
            if (saves != null) saves.resumed();
            boolean single = PresentationController.secondScreen(this, getDisplay()) == DisplayClass.NONE;
            if (f != null && (!single || hasWindowFocus())) f.resume();
            bootProgress.resume();
            showUpdate();
            checkExitNotice();
        }
    }
    private void flushPauseSaves() {
        if (pauseSavesFlushed) return;
        pauseSavesFlushed = true;
        if (saves != null) saves.flush();
    }
    private boolean settingsRequested;
    /** Reuse/reparent the singleTask game, never finish it: NativeActivity.onDestroy exits the game process. */
    private void ensureMainDisplay() {
        if (GameLaunch.onMainScreen(this)) {
            displayMoveRequested = false;
            if (settingsRequested) {
                settingsRequested = false;
                com.aure.totk.setup.SetupActivity.openOnGame(this);
            }
            return;
        }
        if (displayMoveRequested) return;
        displayMoveRequested = true;
        try { GameLaunch.start(this); }
        catch (RuntimeException failed) {
            displayMoveRequested = false;
            Log.w("TotkGame", "Could not return the game task to the main display", failed);
        }
    }
    @Override protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        settingsRequested |= intent.getBooleanExtra(GameLaunch.OPEN_SETTINGS, false);
        ensureMainDisplay();
    }
    @Override public void onConfigurationChanged(Configuration config) {
        super.onConfigurationChanged(config);
        // Moving a task with the menu on top must not bring its background game back over the menu.
        if (resumed) ensureMainDisplay();
        if (resumed && !displayPaused && !callPaused && !updateOpen && !exitNoticeOpen && keepRunningUnfocused()) nativeGameFocus(true, false);
        if (companion != null && getDisplay() != null) companion.onDisplayChanged(getDisplay().getDisplayId());
        if (sbs3dOverlay != null) sbs3dOverlay.onDisplayChanged();
        if (displaySleep != null) displaySleep.refresh();
        if (audioManager != null) onAudioModeChanged(audioManager.getMode());
    }
    @Override protected void onResume() {
        super.onResume();
        resumed = true;
        if (displaySleep != null) displaySleep.refresh();
        if (audioManager != null) onAudioModeChanged(audioManager.getMode());
        if (!displayPaused) {
            pauseSavesFlushed = false;
            if (saves != null) saves.resumed();
        }
        applyFrameRateHint();
        GameHold.resumed();
        ensureMainDisplay();
        if (!displayPaused && !callPaused && !updateOpen && !exitNoticeOpen && keepRunningUnfocused()) nativeGameFocus(true, false);
        GameFeedback f = feedback;
        if (f != null && !displayPaused) f.resume();
        if (xrBridge != null) xrBridge.onActivityResumed();
        setAndroidGameState(true);
        startGameBoosterKeepalive();
        if (!displayPaused) bootProgress.resume();
        showUpdate();
        checkExitNotice();
    }
    private void checkExitNotice() {
        exitNotice.resume(this, () -> resumed && !displayPaused && bootReady && !updateOpen, open -> {
            exitNoticeOpen = open;
            boolean single = PresentationController.secondScreen(this, getDisplay()) == DisplayClass.NONE;
            nativeGameFocus(hasWindowFocus() && !updateOpen && !open, single || updateOpen || open);
            GameHold.updatePause();
            if (!open) showUpdate();
        });
    }
    @Override public void onTopResumedActivityChanged(boolean top) {
        super.onTopResumedActivityChanged(top);
        nativeGameInputFocus(top); // a release routed to another display must not leave a controller button held
        if (companion != null) companion.ownerTopResumed(top);
    }
    @Override public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        // Quickstep can leave the live recents tile RESUMED. On one display,
        // focus loss must pause too, and focus return need not call onResume.
        // Never apply that policy to multi-resume on a second display.
        if (focused && !callPaused) { try { getWindow().getDecorView().requestFocus(); } catch (Throwable ignored) {} }
        if (callPaused) {
            nativeGameFocus(false, true);
            GameHold.updatePause();
            GameFeedback f = feedback;
            if (f != null) f.pause();
            return;
        }
        if (!displayPaused && !updateOpen && !exitNoticeOpen && keepRunningUnfocused()) {
            nativeGameFocus(true, false);
            GameHold.updatePause();
            GameFeedback f = feedback;
            if (f != null && resumed) f.resume();
            return;
        }
        boolean single = PresentationController.secondScreen(this, getDisplay()) == DisplayClass.NONE;
        nativeGameFocus(focused && !updateOpen && !exitNoticeOpen, single || updateOpen || exitNoticeOpen);
        GameHold.updatePause();
        GameFeedback f = feedback;
        if (single && f != null) {
            if (focused && resumed && !displayPaused) f.resume();
            else f.pause();
        }
    }
    @Override protected void onPause() {
        resumed = false;
        bootProgress.pause();
        applyFrameRateHint();
        exitNotice.pause();
        stopGameBoosterKeepalive();
        setAndroidGameState(false);
        mirrorLogToExternal();
        if (touchOverlay != null) touchOverlay.onPause();
        GameFeedback f = feedback;
        if (f != null) f.pause();   // no motion in the background, and no motor left running
        super.onPause();
        GameHold.paused(this);
    }
    @Override protected void onStop() {
        // Leaving the foreground may be the last chance before the process is killed: push a save made just now.
        flushPauseSaves();
        super.onStop();
    }
    @Override protected void onDestroy() {
        if (sbs3dOverlay != null) { sbs3dOverlay.destroy(); sbs3dOverlay = null; }
        if (xrBridge != null) { xrBridge.close(); xrBridge = null; }
        if (displaySleep != null) { displaySleep.close(); displaySleep = null; }
        unregisterCallGuard();
        exitNotice.pause();
        bootProgress.pause();
        GameHold.destroyed();
        updatePresentPrerotate(0);
        if (companion != null) { companion.close(); companion = null; }
        if (saves != null) { saves.close(1500); saves = null; }
        stopGameBoosterKeepalive();
        setAndroidGameState(false);
        if (touchOverlay != null) { touchOverlay.destroy(); touchOverlay = null; }
        if (feedback != null) { feedback.close(); feedback = null; }
        // Native onDestroy exits the process, so all Java teardown must precede this call.
        super.onDestroy();
    }

    void triggerVmaFlush() {
        if (!vmaFlushing.compareAndSet(false, true)) return;
        new Thread(() -> {
            long[] stats = new long[4];
            try {
                nativeFlushVmaMaps(stats);
            } catch (Throwable t) {
                Log.w("TotkGame", "nativeFlushVmaMaps failed", t);
            } finally {
                vmaFlushing.set(false);
            }
            long before = stats[0], after = stats[1], max = stats[2] > 0 ? stats[2] : 65530L;
            long freed = before - after;
            final String msg = freed > 0
                    ? String.format(java.util.Locale.US, "Map Memory Cleaned: %,d -> %,d / %,d (-%,d)", before, after, max, freed)
                    : String.format(java.util.Locale.US, "Map Memory: %,d / %,d (already clean)", after > 0 ? after : before, max);
            runOnUiThread(() -> {
                if (!isFinishing() && !isDestroyed()) {
                    android.widget.Toast.makeText(TotkActivity.this, msg, android.widget.Toast.LENGTH_LONG).show();
                }
            });
        }, "totk-vma-flush").start();
    }

    @Override public boolean dispatchKeyEvent(KeyEvent event) {
        if (event != null) {
            int code = event.getKeyCode();
            boolean down = event.getAction() == KeyEvent.ACTION_DOWN;
            if (sbs3dOverlay != null && (code == KeyEvent.KEYCODE_BUTTON_THUMBL || code == KeyEvent.KEYCODE_BUTTON_THUMBR)) {
                if (code == KeyEvent.KEYCODE_BUTTON_THUMBL) sbsThumbLDown = down;
                if (code == KeyEvent.KEYCODE_BUTTON_THUMBR) sbsThumbRDown = down;
                if (down && event.getRepeatCount() == 0 && sbsThumbLDown && sbsThumbRDown) {
                    runOnUiThread(() -> { if (sbs3dOverlay != null) sbs3dOverlay.toggleDialog(); });
                    return true;
                }
            }
            if (code == KeyEvent.KEYCODE_BUTTON_L1 || code == KeyEvent.KEYCODE_BUTTON_R1 || code == KeyEvent.KEYCODE_BUTTON_SELECT) {
                if (code == KeyEvent.KEYCODE_BUTTON_L1) vmaL1Down = down;
                if (code == KeyEvent.KEYCODE_BUTTON_R1) vmaR1Down = down;
                if (code == KeyEvent.KEYCODE_BUTTON_SELECT) vmaSelectDown = down;
                if (down && event.getRepeatCount() == 0 && vmaL1Down && vmaR1Down && vmaSelectDown) {
                    triggerVmaFlush();
                    return true;
                }
            }
        }
        return super.dispatchKeyEvent(event);
    }
}
