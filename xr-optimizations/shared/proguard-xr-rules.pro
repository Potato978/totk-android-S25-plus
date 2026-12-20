# TFLite GPU delegate & interpreter native bindings
-keep class org.tensorflow.lite.** { *; }
-dontwarn org.tensorflow.lite.gpu.GpuDelegateFactory$Options

# Media3 + custom libffmpegJNI.so (XPlayer2-Mirror)
-keep class androidx.media3.decoder.ffmpeg.** { *; }
-keepclasseswithmembernames class * { native <methods>; }

# XREAL USB HID & IMU reflection / packet handlers
-keep class com.teleteh.xplayer2.glasses.** { *; }

# TotK Android JNI bridge (totk-android-S25-plus)
-keep class com.aure.totk.** { native <methods>; }
