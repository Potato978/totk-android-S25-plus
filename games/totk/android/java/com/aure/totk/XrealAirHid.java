package com.aure.totk;

import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.hardware.usb.UsbConstants;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbDeviceConnection;
import android.hardware.usb.UsbEndpoint;
import android.hardware.usb.UsbInterface;
import android.hardware.usb.UsbManager;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.zip.Adler32;
import java.util.zip.CRC32;

/**
 * Pure Android UsbManager HID controller for XREAL Air / Air 2 / Air 2 Pro / Air 2 Ultra.
 * No Shizuku or root required, and no manifest USB_DEVICE_ATTACHED filter (never fights XPlayer2).
 * Switches the glasses' hardware display mode between 2D (1920x1080) and Full-SBS 3D (3840x1080).
 */
final class XrealAirHid {
    private static final String TAG = "TotkXrealHid";
    private static final String ACTION_USB_PERMISSION = "com.aure.totk.USB_PERMISSION_XREAL";

    private static final int XREAL_VID = 0x3318;
    private static final int[] AIR_PIDS = {
            0x0424, // XREAL Air
            0x0428, // XREAL Air 2
            0x0432, // XREAL Air 2 Pro
            0x0426  // XREAL Air 2 Ultra
    };

    private static final int CMD_GET_DISP_MODE = 0x0007;
    private static final int CMD_SET_DISP_MODE = 0x0008;
    static final byte MODE_2D_60HZ       = 0x01; // 1920x1080 @ 60Hz
    static final byte MODE_FULL_SBS_60HZ = 0x03; // 3840x1080 @ 60Hz

    private final Context ctx;
    private final UsbManager usbManager;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final ExecutorService io = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "XrealAirHid-IO");
        t.setDaemon(true);
        return t;
    });
    private final Runnable onStatusChanged;

    private BroadcastReceiver permReceiver;
    private volatile boolean permissionPending;
    private volatile boolean switchedTo3dByUs;
    private volatile String lastStatus = "";
    private volatile byte pendingTargetMode = 0;
    private int reqSeq = 1;
    private volatile boolean closed;

    XrealAirHid(Context context, Runnable onStatusChanged) {
        this.ctx = context.getApplicationContext();
        this.usbManager = (UsbManager) this.ctx.getSystemService(Context.USB_SERVICE);
        this.onStatusChanged = onStatusChanged;
    }

    static boolean isXrealAirDevice(UsbDevice d) {
        if (d == null || d.getVendorId() != XREAL_VID) return false;
        int pid = d.getProductId();
        for (int p : AIR_PIDS) {
            if (p == pid) return true;
        }
        return false;
    }

    UsbDevice findGlasses() {
        if (usbManager == null) return null;
        try {
            Map<String, UsbDevice> list = usbManager.getDeviceList();
            if (list == null) return null;
            for (UsbDevice d : list.values()) {
                if (isXrealAirDevice(d)) return d;
            }
        } catch (Throwable t) {
            Log.w(TAG, "USB device enumeration failed", t);
        }
        return null;
    }

    String modelName(UsbDevice d) {
        if (d == null) return "XREAL Air";
        switch (d.getProductId()) {
            case 0x0424: return "XREAL Air";
            case 0x0428: return "XREAL Air 2";
            case 0x0432: return "XREAL Air 2 Pro";
            case 0x0426: return "XREAL Air 2 Ultra";
            default: return "XREAL Air";
        }
    }

    boolean wasSwitchedByUs() { return switchedTo3dByUs; }
    String getLastStatus() { return lastStatus; }

    void requestFullSbs3d() {
        requestDisplayMode(MODE_FULL_SBS_60HZ);
    }

    void restore2dIfSwitched() {
        if (!switchedTo3dByUs) return;
        UsbDevice dev = findGlasses();
        if (dev == null || usbManager == null || !usbManager.hasPermission(dev)) {
            switchedTo3dByUs = false;
            return;
        }
        switchedTo3dByUs = false;
        // Run synchronously with short timeout if closing, or async on io executor
        if (closed) {
            sendDisplayModeBlocking(dev, MODE_2D_60HZ);
        } else {
            io.execute(() -> sendDisplayModeBlocking(dev, MODE_2D_60HZ));
        }
    }

    void requestDisplayMode(byte targetMode) {
        if (closed || usbManager == null) return;
        UsbDevice dev = findGlasses();
        if (dev == null) return;

        if (usbManager.hasPermission(dev)) {
            io.execute(() -> sendDisplayModeBlocking(dev, targetMode));
            return;
        }
        if (permissionPending) {
            pendingTargetMode = targetMode;
            return;
        }
        permissionPending = true;
        pendingTargetMode = targetMode;
        ensureReceiverRegistered();
        setStatus("Requesting USB permission for " + modelName(dev) + "...");
        try {
            Intent intent = new Intent(ACTION_USB_PERMISSION);
            intent.setPackage(ctx.getPackageName()); // Required on Android 14+ for FLAG_MUTABLE
            int flags = PendingIntent.FLAG_UPDATE_CURRENT;
            if (Build.VERSION.SDK_INT >= 31) flags |= PendingIntent.FLAG_MUTABLE;
            PendingIntent pi = PendingIntent.getBroadcast(ctx, 0, intent, flags);
            usbManager.requestPermission(dev, pi);
        } catch (Throwable t) {
            permissionPending = false;
            Log.e(TAG, "requestPermission failed", t);
            setStatus("USB permission request failed");
        }
    }

    private void ensureReceiverRegistered() {
        if (permReceiver != null) return;
        permReceiver = new BroadcastReceiver() {
            @Override public void onReceive(Context context, Intent intent) {
                if (intent == null || !ACTION_USB_PERMISSION.equals(intent.getAction())) return;
                permissionPending = false;
                boolean granted = intent.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false);
                UsbDevice dev = findGlasses();
                if (granted && dev != null && !closed) {
                    byte target = pendingTargetMode != 0 ? pendingTargetMode : MODE_FULL_SBS_60HZ;
                    pendingTargetMode = 0;
                    io.execute(() -> sendDisplayModeBlocking(dev, target));
                } else {
                    setStatus("USB permission denied (hold Brightness+ on glasses for 3D)");
                }
            }
        };
        IntentFilter filter = new IntentFilter(ACTION_USB_PERMISSION);
        if (Build.VERSION.SDK_INT >= 33) {
            ctx.registerReceiver(permReceiver, filter, Context.RECEIVER_NOT_EXPORTED);
        } else {
            ctx.registerReceiver(permReceiver, filter);
        }
    }

    private void setStatus(String s) {
        lastStatus = s;
        System.err.println("[xreal-hid] " + s);
        if (onStatusChanged != null) main.post(onStatusChanged);
    }

    private void sendDisplayModeBlocking(UsbDevice dev, byte targetMode) {
        UsbDeviceConnection conn = null;
        UsbInterface mcuIface = null;
        try {
            mcuIface = findMcuInterface(dev);
            if (mcuIface == null) {
                Log.w(TAG, "MCU HID interface not found on " + modelName(dev));
                setStatus(modelName(dev) + ": MCU interface unavailable");
                return;
            }
            UsbEndpoint epOut = null, epIn = null;
            for (int i = 0; i < mcuIface.getEndpointCount(); i++) {
                UsbEndpoint ep = mcuIface.getEndpoint(i);
                if (ep.getDirection() == UsbConstants.USB_DIR_OUT) epOut = ep;
                else if (ep.getDirection() == UsbConstants.USB_DIR_IN) epIn = ep;
            }
            if (epOut == null || epIn == null) {
                Log.w(TAG, "MCU HID endpoints missing on iface " + mcuIface.getId());
                return;
            }

            conn = usbManager.openDevice(dev);
            if (conn == null || !conn.claimInterface(mcuIface, true)) {
                Log.w(TAG, "Failed to open/claim MCU interface on " + modelName(dev));
                setStatus(modelName(dev) + ": USB busy");
                return;
            }

            // Drain any stale HID IN packets before probing CMD_GET_DISP_MODE (0x0007)
            byte[] drain = new byte[64];
            for (int d = 0; d < 4; d++) {
                if (conn.bulkTransfer(epIn, drain, drain.length, 25) <= 0) break;
            }
            // Probe with read-only CMD_GET_DISP_MODE (0x0007) to lock onto the exact firmware framing
            // and avoid bouncing DP if the glasses are already in the requested mode.
            boolean useAdler = true;
            boolean lenIncludesHeader = true;
            int currentMode = -1;

            boolean[][] variants = {
                    {true,  true},  // Adler32, length = 17 + dataLen
                    {true,  false}, // Adler32, length = dataLen
                    {false, true},  // IEEE CRC32, length = 17 + dataLen
                    {false, false}  // IEEE CRC32, length = dataLen
            };

            for (boolean[] v : variants) {
                int modeReply = queryDisplayMode(conn, epOut, epIn, v[0], v[1]);
                if (modeReply >= 0) {
                    useAdler = v[0];
                    lenIncludesHeader = v[1];
                    currentMode = modeReply;
                    Log.i(TAG, "Verified " + modelName(dev) + " MCU framing (adler=" + useAdler
                            + ", lenHdr=" + lenIncludesHeader + "), currentMode=" + currentMode);
                    break;
                }
            }

            if (targetMode == MODE_FULL_SBS_60HZ && (currentMode == 3 || currentMode == 4 || currentMode == 9)) {
                setStatus(modelName(dev) + ": Already in Full-SBS 3D");
                return;
            }
            if (targetMode == MODE_2D_60HZ && (currentMode == 1 || currentMode == 5 || currentMode == 10 || currentMode == 11)) {
                setStatus(modelName(dev) + ": Already in 2D");
                return;
            }

            byte[] pkt = buildMcuPacket(CMD_SET_DISP_MODE, new byte[]{targetMode}, useAdler, lenIncludesHeader);
            int sent = conn.bulkTransfer(epOut, pkt, pkt.length, 400);
            Log.i(TAG, "Sent SET_DISP_MODE=" + (targetMode & 0xFF) + " to " + modelName(dev) + " (bytes=" + sent + ")");

            if (sent == pkt.length) {
                // Drain ACK (best effort; display will immediately re-enumerate DP)
                byte[] rx = new byte[64];
                conn.bulkTransfer(epIn, rx, rx.length, 250);
                if (targetMode == MODE_FULL_SBS_60HZ) {
                    switchedTo3dByUs = true;
                    setStatus(modelName(dev) + ": Switched to 3840x1080 Full-SBS 3D");
                } else {
                    switchedTo3dByUs = false;
                    setStatus(modelName(dev) + ": Restored to 2D");
                }
            }
        } catch (Throwable t) {
            Log.e(TAG, "XREAL HID command failed", t);
        } finally {
            if (conn != null) {
                if (mcuIface != null) {
                    try { conn.releaseInterface(mcuIface); } catch (Throwable ignored) {}
                }
                try { conn.close(); } catch (Throwable ignored) {}
            }
        }
    }

    private int queryDisplayMode(UsbDeviceConnection conn, UsbEndpoint epOut, UsbEndpoint epIn,
                                 boolean useAdler, boolean lenIncludesHeader) {
        byte[] pkt = buildMcuPacket(CMD_GET_DISP_MODE, new byte[0], useAdler, lenIncludesHeader);
        int sent = conn.bulkTransfer(epOut, pkt, pkt.length, 250);
        if (sent != pkt.length) return -1;

        byte[] rx = new byte[64];
        for (int tries = 0; tries < 5; tries++) {
            int n = conn.bulkTransfer(epIn, rx, rx.length, 180);
            if (n < 24) return -1;
            if ((rx[0] & 0xFF) != 0xFD) continue;
            int cmd = (rx[15] & 0xFF) | ((rx[16] & 0xFF) << 8);
            if (cmd == CMD_GET_DISP_MODE) {
                // Reply byte 22 is status (0 = ok), byte 23 is current display mode
                int status = rx[22] & 0xFF;
                int mode = rx[23] & 0xFF;
                return status == 0 ? mode : (rx[22] & 0xFF);
            }
        }
        return -1;
    }

    private byte[] buildMcuPacket(int cmdId, byte[] payload, boolean useAdler, boolean lenIncludesHeader) {
        byte[] buf = new byte[64];
        int dataLen = payload != null ? payload.length : 0;
        int lenField = lenIncludesHeader ? (17 + dataLen) : dataLen;
        int reqId = reqSeq++;

        buf[0] = (byte) 0xFD;
        // [1..4] checksum filled below
        putLe16(buf, 5, lenField);
        putLe32(buf, 7, reqId);
        putLe32(buf, 11, 0);
        putLe16(buf, 15, cmdId);
        // [17..21] zeros
        if (dataLen > 0) System.arraycopy(payload, 0, buf, 22, dataLen);

        int chkLen = 17 + dataLen;
        long csum;
        if (useAdler) {
            Adler32 a = new Adler32();
            a.update(buf, 5, chkLen);
            csum = a.getValue();
        } else {
            CRC32 c = new CRC32();
            c.update(buf, 5, chkLen);
            csum = c.getValue();
        }
        putLe32(buf, 1, (int) csum);
        return buf;
    }

    private static UsbInterface findMcuInterface(UsbDevice dev) {
        UsbInterface fallback = null;
        for (int i = 0; i < dev.getInterfaceCount(); i++) {
            UsbInterface iface = dev.getInterface(i);
            if (iface.getInterfaceClass() != UsbConstants.USB_CLASS_HID) continue;
            boolean hasOut = false, hasIn = false;
            for (int e = 0; e < iface.getEndpointCount(); e++) {
                UsbEndpoint ep = iface.getEndpoint(e);
                if (ep.getDirection() == UsbConstants.USB_DIR_OUT) hasOut = true;
                else if (ep.getDirection() == UsbConstants.USB_DIR_IN) hasIn = true;
            }
            if (!hasOut || !hasIn) continue;
            if (iface.getId() == 4) return iface;
            fallback = iface;
        }
        return fallback;
    }

    private static void putLe16(byte[] b, int off, int v) {
        b[off] = (byte) (v & 0xFF);
        b[off + 1] = (byte) ((v >>> 8) & 0xFF);
    }

    private static void putLe32(byte[] b, int off, int v) {
        b[off] = (byte) (v & 0xFF);
        b[off + 1] = (byte) ((v >>> 8) & 0xFF);
        b[off + 2] = (byte) ((v >>> 16) & 0xFF);
        b[off + 3] = (byte) ((v >>> 24) & 0xFF);
    }

    void close() {
        closed = true;
        restore2dIfSwitched();
        if (permReceiver != null) {
            try { ctx.unregisterReceiver(permReceiver); } catch (Throwable ignored) {}
            permReceiver = null;
        }
        io.shutdownNow();
    }
}
