/*
 * Android activity for the PortaPack Mayhem port.
 *
 * Everything on screen is drawn by the native code through SDL (SDLActivity);
 * this class only adds what native code cannot do on Android: getting access to
 * USB SDR dongles. Android apps cannot open /dev/bus/usb themselves, so for each
 * supported dongle (RTL-SDR, ADALM-Pluto) this class asks the user for
 * permission through UsbManager, opens the device and hands its file descriptor
 * to the native SDR layer (platform/src/android/android_usb.cpp).
 *
 * The descriptor stays owned here. On unplug the native side is told first and
 * the connection is only closed when the activity goes away, so a descriptor
 * number is never reused while native code may still hold it.
 *
 * PortaPack desktop port (Android). GPLv3-or-later derived work.
 */

package io.github.cardzerostrum.mayhemport;

import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbDeviceConnection;
import android.hardware.usb.UsbManager;
import android.os.Build;
import android.os.Bundle;
import android.util.Log;
import android.view.WindowManager;

import org.libsdl.app.SDLActivity;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

public class MayhemActivity extends SDLActivity {
    private static final String TAG = "mayhem";
    private static final String ACTION_USB_PERMISSION =
            "io.github.cardzerostrum.mayhemport.USB_PERMISSION";

    /* ADALM-Pluto (normal mode). */
    private static final int PLUTO_VID = 0x0456;
    private static final int PLUTO_PID = 0xb673;

    /* librtlsdr's known_devices[] (rtl-sdr v2.0.2): {vid, pid}. Keep in sync with
     * res/xml/usb_device_filter.xml and android_usb.cpp. */
    private static final int[][] RTL_DEVICES = {
        {0x0bda, 0x2832}, {0x0bda, 0x2838}, {0x0413, 0x6680}, {0x0413, 0x6f0f},
        {0x0458, 0x707f}, {0x0ccd, 0x00a9}, {0x0ccd, 0x00b3}, {0x0ccd, 0x00b4},
        {0x0ccd, 0x00b5}, {0x0ccd, 0x00b7}, {0x0ccd, 0x00b8}, {0x0ccd, 0x00b9},
        {0x0ccd, 0x00c0}, {0x0ccd, 0x00c6}, {0x0ccd, 0x00d3}, {0x0ccd, 0x00d7},
        {0x0ccd, 0x00e0}, {0x1554, 0x5020}, {0x15f4, 0x0131}, {0x15f4, 0x0133},
        {0x185b, 0x0620}, {0x185b, 0x0650}, {0x185b, 0x0680}, {0x1b80, 0xd393},
        {0x1b80, 0xd394}, {0x1b80, 0xd395}, {0x1b80, 0xd397}, {0x1b80, 0xd398},
        {0x1b80, 0xd39d}, {0x1b80, 0xd3a4}, {0x1b80, 0xd3a8}, {0x1b80, 0xd3af},
        {0x1b80, 0xd3b0}, {0x1d19, 0x1101}, {0x1d19, 0x1102}, {0x1d19, 0x1103},
        {0x1d19, 0x1104}, {0x1f4d, 0xa803}, {0x1f4d, 0xb803}, {0x1f4d, 0xc803},
        {0x1f4d, 0xd286}, {0x1f4d, 0xd803},
    };

    /* Implemented in libmain.so (android_usb.cpp). */
    private static native void nativeUsbAttached(int fd, int vid, int pid, String product,
                                                 String serial, String path);
    private static native void nativeUsbDetached(String path);

    private UsbManager usbManager;
    /* Open connections by device path (/dev/bus/usb/BBB/DDD). */
    private final Map<String, UsbDeviceConnection> connections = new HashMap<>();
    /* Connections of unplugged devices, closed in onDestroy(). */
    private final List<UsbDeviceConnection> retired = new ArrayList<>();
    /* Devices waiting for the permission dialog; one dialog at a time. */
    private final ArrayDeque<UsbDevice> permissionQueue = new ArrayDeque<>();
    private boolean askingPermission = false;
    private boolean receiverRegistered = false;

    @Override
    protected String[] getLibraries() {
        return new String[] {"SDL2", "main"};
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (mBrokenLibraries) return;

        /* An SDR receiver is watched, not touched: keep the screen on. The
         * firmware's own backlight timeout still blanks the panel area. */
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        usbManager = (UsbManager) getSystemService(Context.USB_SERVICE);

        IntentFilter filter = new IntentFilter();
        filter.addAction(ACTION_USB_PERMISSION);
        filter.addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED);
        filter.addAction(UsbManager.ACTION_USB_DEVICE_DETACHED);
        if (Build.VERSION.SDK_INT >= 33) {
            registerReceiver(usbReceiver, filter, Context.RECEIVER_NOT_EXPORTED);
        } else {
            registerReceiver(usbReceiver, filter);
        }
        receiverRegistered = true;

        /* Started by plugging a dongle in: the system already granted access. */
        handleIntent(getIntent());
        scanUsb();
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        handleIntent(intent);
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (!mBrokenLibraries && usbManager != null) scanUsb();
    }

    @Override
    protected void onDestroy() {
        if (receiverRegistered) {
            try {
                unregisterReceiver(usbReceiver);
            } catch (IllegalArgumentException ignored) {
            }
            receiverRegistered = false;
        }
        for (UsbDeviceConnection c : connections.values()) c.close();
        for (UsbDeviceConnection c : retired) c.close();
        connections.clear();
        retired.clear();
        super.onDestroy();
    }

    /* Called from native code (any thread) when the setup screen wants the
     * device list refreshed. */
    @SuppressWarnings("unused")
    public void rescanUsb() {
        runOnUiThread(this::scanUsb);
    }

    private static boolean isSupported(UsbDevice d) {
        final int vid = d.getVendorId();
        final int pid = d.getProductId();
        if (vid == PLUTO_VID && pid == PLUTO_PID) return true;
        for (int[] e : RTL_DEVICES) {
            if (e[0] == vid && e[1] == pid) return true;
        }
        return false;
    }

    private void handleIntent(Intent intent) {
        if (intent == null || usbManager == null) return;
        if (UsbManager.ACTION_USB_DEVICE_ATTACHED.equals(intent.getAction())) {
            UsbDevice d = intent.getParcelableExtra(UsbManager.EXTRA_DEVICE);
            if (d != null && isSupported(d)) attach(d);
        }
    }

    private void scanUsb() {
        if (usbManager == null) return;
        for (UsbDevice d : usbManager.getDeviceList().values()) {
            if (isSupported(d)) attach(d);
        }
    }

    /* Opens the device if permitted, otherwise queues a permission request. */
    private void attach(UsbDevice d) {
        if (connections.containsKey(d.getDeviceName())) return;
        if (usbManager.hasPermission(d)) {
            open(d);
            return;
        }
        for (UsbDevice q : permissionQueue) {
            if (q.getDeviceName().equals(d.getDeviceName())) return;
        }
        permissionQueue.add(d);
        askNextPermission();
    }

    private void askNextPermission() {
        if (askingPermission || permissionQueue.isEmpty()) return;
        UsbDevice d = permissionQueue.peek();
        int flags = 0;
        if (Build.VERSION.SDK_INT >= 31) flags |= PendingIntent.FLAG_MUTABLE;
        Intent i = new Intent(ACTION_USB_PERMISSION).setPackage(getPackageName());
        PendingIntent pi = PendingIntent.getBroadcast(this, 0, i, flags);
        askingPermission = true;
        usbManager.requestPermission(d, pi);
    }

    private void open(UsbDevice d) {
        UsbDeviceConnection c = usbManager.openDevice(d);
        if (c == null) {
            Log.w(TAG, "cannot open " + d.getDeviceName());
            return;
        }
        connections.put(d.getDeviceName(), c);
        String serial = null;
        try {
            serial = c.getSerial();
        } catch (SecurityException ignored) {
        }
        String product = d.getProductName();
        if (d.getVendorId() == PLUTO_VID && (product == null || product.isEmpty())) {
            product = "PlutoSDR";
        }
        Log.i(TAG, "opened " + d.getDeviceName() + " fd=" + c.getFileDescriptor());
        nativeUsbAttached(c.getFileDescriptor(), d.getVendorId(), d.getProductId(),
                          product, serial, d.getDeviceName());
    }

    private void detach(UsbDevice d) {
        UsbDeviceConnection c = connections.remove(d.getDeviceName());
        if (c == null) return;
        nativeUsbDetached(d.getDeviceName());
        retired.add(c);
    }

    private final BroadcastReceiver usbReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            final String action = intent.getAction();
            final UsbDevice d = intent.getParcelableExtra(UsbManager.EXTRA_DEVICE);
            if (ACTION_USB_PERMISSION.equals(action)) {
                askingPermission = false;
                UsbDevice asked = permissionQueue.poll();
                UsbDevice target = d != null ? d : asked;
                if (target != null && usbManager.hasPermission(target)) open(target);
                askNextPermission();
            } else if (UsbManager.ACTION_USB_DEVICE_ATTACHED.equals(action)) {
                if (d != null && isSupported(d)) attach(d);
            } else if (UsbManager.ACTION_USB_DEVICE_DETACHED.equals(action)) {
                if (d != null) {
                    permissionQueue.removeIf(q -> q.getDeviceName().equals(d.getDeviceName()));
                    detach(d);
                }
            }
        }
    };
}
