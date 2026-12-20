package com.aure.totk;

import android.os.SystemClock;
import android.util.Log;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Locale;
import java.util.zip.CRC32;

/** Cemuhook DSU (UDP 127.0.0.1:26760) motion client modeled on Eden/Yuzu's udp_client.
 * Works with Joycon2Android (Switch 2 Pro Controller / Joy-Con 2). Pure Android SDK. */
public final class DsuMotionClient {
    private static final String TAG = "TotkDsu";
    public static final String DEFAULT_HOST = "127.0.0.1";
    public static final int DEFAULT_PORT = 26760;
    private static final int MSG_PORT_INFO = 0x100001;
    private static final int MSG_CONTROLLER_DATA = 0x100002;
    private static final float DEG_TO_RAD = (float) (Math.PI / 180.0);

    private volatile boolean running;
    private volatile long lastPacketMs;
    private volatile String axisMode = "";
    private volatile boolean gamepadEnabled = false;
    private volatile boolean swapFace = false;
    private volatile Runnable sbsChordCallback;
    private long lastButtonMask = 0L;
    private boolean lastSticksNonZero = false;
    private boolean lastSbsChord = false;
    private long lastSbsChordMs = 0L;
    void setAxisMode(String mode) { this.axisMode = mode == null ? "" : mode; }
    void setGamepadEnabled(boolean enabled) { this.gamepadEnabled = enabled; if (!enabled) releaseGamepad(); }
    void setSwapFace(boolean swap) { this.swapFace = swap; }
    void setSbsChordCallback(Runnable cb) { this.sbsChordCallback = cb; }

    private void releaseGamepad() {
        long held = lastButtonMask;
        if (held != 0L) {
            lastButtonMask = 0L;
            try { TotkActivity.nativeTouchButton(held, false); } catch (Throwable ignored) {}
        }
        if (lastSticksNonZero) {
            lastSticksNonZero = false;
            try {
                TotkActivity.nativeTouchStick(0, 0f, 0f);
                TotkActivity.nativeTouchStick(1, 0f, 0f);
            } catch (Throwable ignored) {}
        }
        lastSbsChord = false;
    }

    private void processGamepad(ByteBuffer bb) {
        if (!gamepadEnabled) return;
        // Cemuhook DSU 0x100002 layout: bytes 32..35 = uint32 packetNumber!
        // Buttons start at byte 36, sticks at 40..43, analog R2/L2 at 54..55.
        int b1 = bb.get(36) & 0xff;
        int b2 = bb.get(37) & 0xff;
        int r2Analog = bb.get(54) & 0xff;
        int l2Analog = bb.get(55) & 0xff;

        // Cemuhook DSU -> Switch bitmask (matches frontend_android.c / TouchOverlay.java):
        // SW_A=0, SW_B=1, SW_X=2, SW_Y=3, SW_LS=4, SW_RS=5, SW_L=6, SW_R=7,
        // SW_ZL=8, SW_ZR=9, SW_PLUS=10, SW_MINUS=11, SW_LEFT=12, SW_UP=13, SW_RIGHT=14, SW_DOWN=15
        long mask = 0L;
        if ((b1 & 0x01) != 0) mask |= (1L << 11); // Minus / Share
        if ((b1 & 0x02) != 0) mask |= (1L << 4);  // L3
        if ((b1 & 0x04) != 0) mask |= (1L << 5);  // R3
        if ((b1 & 0x08) != 0) mask |= (1L << 10); // Plus / Options
        if ((b1 & 0x10) != 0) mask |= (1L << 13); // D-Up
        if ((b1 & 0x20) != 0) mask |= (1L << 14); // D-Right
        if ((b1 & 0x40) != 0) mask |= (1L << 15); // D-Down
        if ((b1 & 0x80) != 0) mask |= (1L << 12); // D-Left

        if ((b2 & 0x01) != 0 || l2Analog > 128) mask |= (1L << 8); // ZL / L2
        if ((b2 & 0x02) != 0 || r2Analog > 128) mask |= (1L << 9); // ZR / R2
        if ((b2 & 0x04) != 0) mask |= (1L << 6); // L / L1
        if ((b2 & 0x08) != 0) mask |= (1L << 7); // R / R1

        boolean north = (b2 & 0x10) != 0; // Triangle / X
        boolean east  = (b2 & 0x20) != 0; // Circle / A
        boolean south = (b2 & 0x40) != 0; // Cross / B
        boolean west  = (b2 & 0x80) != 0; // Square / Y
        if (swapFace) {
            if (south) mask |= (1L << 0); // A
            if (east)  mask |= (1L << 1); // B
            if (west)  mask |= (1L << 2); // X
            if (north) mask |= (1L << 3); // Y
        } else {
            if (east)  mask |= (1L << 0); // A
            if (south) mask |= (1L << 1); // B
            if (north) mask |= (1L << 2); // X
            if (west)  mask |= (1L << 3); // Y
        }

        // L3 + R3 chord opens live 3D (SBS) menu even over DSU without Shizuku (1s debounce)
        boolean chord = (mask & ((1L << 4) | (1L << 5))) == ((1L << 4) | (1L << 5));
        if (chord && !lastSbsChord) {
            long nowMs = SystemClock.elapsedRealtime();
            if (nowMs - lastSbsChordMs >= 1000L) {
                lastSbsChordMs = nowMs;
                Runnable cb = sbsChordCallback;
                if (cb != null) cb.run();
            }
        }
        lastSbsChord = chord;

        long changed = mask ^ lastButtonMask;
        if (changed != 0L) {
            long pressed = changed & mask;
            long released = changed & ~mask;
            try {
                if (pressed != 0L) TotkActivity.nativeTouchButton(pressed, true);
                if (released != 0L) TotkActivity.nativeTouchButton(released, false);
            } catch (Throwable ignored) {}
            lastButtonMask = mask;
        }

        // Cemuhook sticks: 0..255 (128 center; Y=255 is UP, Y=0 is DOWN).
        // nativeTouchStick expects Android Y convention (up = -1, down = +1).
        float lx = ((bb.get(40) & 0xff) - 128) / 127.0f;
        float ly = (128 - (bb.get(41) & 0xff)) / 127.0f;
        float rx = ((bb.get(42) & 0xff) - 128) / 127.0f;
        float ry = (128 - (bb.get(43) & 0xff)) / 127.0f;
        boolean nonZero = Math.abs(lx) > 0.04f || Math.abs(ly) > 0.04f || Math.abs(rx) > 0.04f || Math.abs(ry) > 0.04f;
        if (nonZero || lastSticksNonZero) {
            try {
                TotkActivity.nativeTouchStick(0, lx, ly);
                TotkActivity.nativeTouchStick(1, rx, ry);
            } catch (Throwable ignored) {}
            lastSticksNonZero = nonZero;
        }
    }
    private Thread thread;
    private DatagramSocket socket;
    private boolean reportedLive;

    boolean isActive() {
        return running && (SystemClock.elapsedRealtime() - lastPacketMs) < 500L;
    }

    synchronized void start() {
        if (running) return;
        running = true;
        reportedLive = false;
        thread = new Thread(this::loop, "totk-dsu-gyro");
        thread.setDaemon(true);
        thread.start();
    }

    synchronized void stop() {
        running = false;
        if (socket != null) {
            try { socket.close(); } catch (Throwable ignored) {}
            socket = null;
        }
        if (thread != null) {
            thread.interrupt();
            thread = null;
        }
    }

    /** One-shot diagnostic probe used by S25+ Tweaks & QoL -> Test DSU Gyro. Runs on a background thread. */
    public static String probeOnce(String host, int port) {
        byte[] recvBuf = new byte[128];
        int clientId = (int) (SystemClock.elapsedRealtime() & 0x7fffffff);
        try (DatagramSocket sock = new DatagramSocket()) {
            sock.setSoTimeout(1200);
            InetAddress addr = InetAddress.getByName(host);
            byte[] infoPkt = buildInfoPacket(clientId);
            byte[] regAll = buildRegisterPacket(clientId, (byte) 0, (byte) 0);
            byte[] reg0 = buildRegisterPacket(clientId, (byte) 1, (byte) 0);
            sock.send(new DatagramPacket(infoPkt, infoPkt.length, addr, port));
            sock.send(new DatagramPacket(regAll, regAll.length, addr, port));
            sock.send(new DatagramPacket(reg0, reg0.length, addr, port));

            DatagramPacket in = new DatagramPacket(recvBuf, recvBuf.length);
            long deadline = SystemClock.elapsedRealtime() + 1800L;
            int infoReplies = 0;
            while (SystemClock.elapsedRealtime() < deadline) {
                try {
                    sock.receive(in);
                    if (in.getLength() < 24) continue;
                    ByteBuffer bb = ByteBuffer.wrap(recvBuf, 0, in.getLength()).order(ByteOrder.LITTLE_ENDIAN);
                    if (bb.get(0) != 'D' || bb.get(1) != 'S' || bb.get(2) != 'U' || bb.get(3) != 'S') continue;
                    int msgType = bb.getInt(16);
                    if (msgType == MSG_PORT_INFO) { infoReplies++; continue; }
                    if (msgType == MSG_CONTROLLER_DATA && in.getLength() >= 100) {
                        int slot = bb.get(20) & 0xff;
                        int state = bb.get(21) & 0xff;
                        float ax = bb.getFloat(76), ay = bb.getFloat(80), az = bb.getFloat(84);
                        float gp = bb.getFloat(88), gy = bb.getFloat(92), gr = bb.getFloat(96);
                        return String.format(Locale.ROOT,
                                "CONNECTED! Slot %d (state=%d)\nAccel(g): %.2f, %.2f, %.2f\nGyro(deg/s): P=%.1f, Y=%.1f, R=%.1f",
                                slot, state, ax, ay, az, gp, gy, gr);
                    }
                } catch (java.net.SocketTimeoutException ignored) {
                    break;
                }
            }
            if (infoReplies > 0) {
                return "DSU server replied (" + infoReplies + " port info packets) on " + host + ":" + port
                        + ", but no controller is streaming motion yet.\nAssign your Switch 2 Pro Controller to Player 1 in Joycon2Android.";
            }
            return "No response from " + host + ":" + port + ".\n\nIn Joycon2Android:\n1. Connect your Switch 2 Pro Controller & assign to Player 1.\n2. On the Output card, choose 'Other emulator' (or enable Motion/DSU) so status shows 'On: gamepad, motion'.";
        } catch (Throwable err) {
            return "DSU test error: " + err;
        }
    }

    private void loop() {
        byte[] recvBuf = new byte[128];
        int clientId = (int) (SystemClock.elapsedRealtime() & 0x7fffffff);

        try (DatagramSocket sock = new DatagramSocket()) {
            socket = sock;
            sock.setSoTimeout(250);
            InetAddress localhost = InetAddress.getByName(DEFAULT_HOST);

            byte[] infoPkt = buildInfoPacket(clientId);
            byte[] regAll = buildRegisterPacket(clientId, (byte) 0, (byte) 0);
            byte[] reg0 = buildRegisterPacket(clientId, (byte) 1, (byte) 0);
            byte[] reg1 = buildRegisterPacket(clientId, (byte) 1, (byte) 1);
            DatagramPacket outInfo = new DatagramPacket(infoPkt, infoPkt.length, localhost, DEFAULT_PORT);
            DatagramPacket outAll = new DatagramPacket(regAll, regAll.length, localhost, DEFAULT_PORT);
            DatagramPacket out0 = new DatagramPacket(reg0, reg0.length, localhost, DEFAULT_PORT);
            DatagramPacket out1 = new DatagramPacket(reg1, reg1.length, localhost, DEFAULT_PORT);
            DatagramPacket in = new DatagramPacket(recvBuf, recvBuf.length);
            long lastReg = 0L;

            while (running) {
                long now = SystemClock.elapsedRealtime();
                if (now - lastReg >= 1500L) {
                    try {
                        sock.send(outInfo);
                        sock.send(outAll);
                        sock.send(out0);
                        sock.send(out1);
                    } catch (Throwable ignored) {}
                    lastReg = now;
                }
                try {
                    sock.receive(in);
                    if (in.getLength() < 100) continue;
                    ByteBuffer bb = ByteBuffer.wrap(recvBuf, 0, in.getLength()).order(ByteOrder.LITTLE_ENDIAN);
                    if (bb.get(0) != 'D' || bb.get(1) != 'S' || bb.get(2) != 'U' || bb.get(3) != 'S') continue;
                    int msgType = bb.getInt(16);
                    if (msgType != MSG_CONTROLLER_DATA) continue;
                    int slotState = bb.get(21) & 0xff;
                    if (slotState == 0) continue;
                    processGamepad(bb);

                    // Cemuhook DSU payload (G and deg/s)
                    float dsuAx = bb.getFloat(76);
                    float dsuAy = bb.getFloat(80);
                    float dsuAz = bb.getFloat(84);
                    float pitch = bb.getFloat(88) * DEG_TO_RAD;
                    float yaw   = bb.getFloat(92) * DEG_TO_RAD;
                    float roll  = bb.getFloat(96) * DEG_TO_RAD;

                    if (!Float.isFinite(dsuAx) || !Float.isFinite(pitch)) continue;

                    // Restored original working Eden/Yuzu DSU -> TotK Native MotionAxes frame (x=right, y=forward, z=up; flat z=-1g)
                    float ax = dsuAx;
                    float ay = -dsuAz;
                    float az = dsuAy;
                    float gx = pitch;
                    float gy = -roll;
                    float gz = yaw;
                    String mode = axisMode;
                    if ("flip_lr".equals(mode)) { gy = -gy; gz = -gz; }
                    else if ("flip_yaw".equals(mode)) { gz = -gz; }
                    else if ("flip_roll".equals(mode)) { gy = -gy; }
                    else if ("flip_pitch".equals(mode)) { gx = -gx; }

                    lastPacketMs = SystemClock.elapsedRealtime();
                    if (!reportedLive) {
                        reportedLive = true;
                        int slot = bb.get(20) & 0xff;
                        Log.i(TAG, "DSU controller motion connected on slot " + slot);
                        TotkActivity.nativeMotionLive(true, "DSU slot " + slot + " (Joycon2Android)");
                    }
                    TotkActivity.nativeMotion(ax, ay, az, gx, gy, gz);
                } catch (java.net.SocketTimeoutException timeout) {
                    if (reportedLive && (SystemClock.elapsedRealtime() - lastPacketMs) > 2000L) {
                        reportedLive = false;
                        Log.i(TAG, "DSU controller motion idle; falling back to device gyro");
                        releaseGamepad();
                    }
                } catch (Throwable ignored) {}
            }
        } catch (Throwable failed) {
            Log.w(TAG, "DSU motion client error", failed);
        } finally {
            releaseGamepad();
            socket = null;
        }
    }

    private static byte[] buildInfoPacket(int clientId) {
        ByteBuffer bb = ByteBuffer.allocate(28).order(ByteOrder.LITTLE_ENDIAN);
        bb.put((byte) 'D').put((byte) 'S').put((byte) 'U').put((byte) 'C');
        bb.putShort((short) 1001);
        bb.putShort((short) 12);
        bb.putInt(0);
        bb.putInt(clientId);
        bb.putInt(MSG_PORT_INFO);
        bb.putInt(4);
        bb.put((byte) 0).put((byte) 1).put((byte) 2).put((byte) 3);
        byte[] bytes = bb.array();
        CRC32 crc = new CRC32();
        crc.update(bytes);
        bb.putInt(8, (int) crc.getValue());
        return bytes;
    }

    private static byte[] buildRegisterPacket(int clientId, byte flags, byte slot) {
        ByteBuffer bb = ByteBuffer.allocate(28).order(ByteOrder.LITTLE_ENDIAN);
        bb.put((byte) 'D').put((byte) 'S').put((byte) 'U').put((byte) 'C');
        bb.putShort((short) 1001);
        bb.putShort((short) 12);
        bb.putInt(0);
        bb.putInt(clientId);
        bb.putInt(MSG_CONTROLLER_DATA);
        bb.put(flags);
        bb.put(slot);
        for (int i = 0; i < 6; i++) bb.put((byte) 0);
        byte[] bytes = bb.array();
        CRC32 crc = new CRC32();
        crc.update(bytes);
        bb.putInt(8, (int) crc.getValue());
        return bytes;
    }
}
