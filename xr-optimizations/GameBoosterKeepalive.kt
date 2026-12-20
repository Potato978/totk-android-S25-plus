package com.aure.totk

import android.app.Activity
import android.app.GameManager
import android.app.GameState
import android.os.Build
import android.os.SystemClock
import android.view.InputDevice
import android.view.InputEvent
import android.view.WindowManager

class GameBoosterKeepalive(private val activity: Activity) {
    private var lastKeepaliveMs = 0L

    fun onGameplayResumed(isLoading: Boolean = false) {
        activity.window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        // Avoid Android's low-ceiling sustained mode; let totk_thermal_drs.h manage headroom.
        activity.window.setSustainedPerformanceMode(false)
        publishGameState(isLoading)
    }

    fun publishGameState(isLoading: Boolean) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.TIRAMISU) return
        val gm = activity.getSystemService(GameManager::class.java) ?: return
        val mode = if (isLoading) GameState.MODE_NONE else GameState.MODE_GAMEPLAY_UNINTERRUPTIBLE
        gm.setGameState(GameState(isLoading, mode))
    }

    /** Call from TotkActivity.dispatchKeyEvent / dispatchGenericMotionEvent. */
    fun onControllerInput(event: InputEvent) {
        val src = event.source
        val isGamepad = (src and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD ||
                        (src and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK
        if (!isGamepad) return
        val now = SystemClock.uptimeMillis()
        if (now - lastKeepaliveMs >= 15_000L) {
            lastKeepaliveMs = now
            // Refresh One UI / Activity user-interaction timer without injecting synthetic touches.
            activity.onUserInteraction()
            activity.window.decorView.keepScreenOn = true
        }
    }
}
