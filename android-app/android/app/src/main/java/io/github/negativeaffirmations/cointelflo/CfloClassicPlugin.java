package io.github.negativeaffirmations.cointelflo;

import android.annotation.SuppressLint;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothClass;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothManager;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;

import androidx.core.content.ContextCompat;

import com.getcapacitor.JSObject;
import com.getcapacitor.Plugin;
import com.getcapacitor.PluginCall;
import com.getcapacitor.PluginMethod;
import com.getcapacitor.annotation.CapacitorPlugin;

/**
 * Classic Bluetooth (BR/EDR) discovery for the Phone page, started only by the user (one ~12 s inquiry per tap).
 * The scanners' boards can't do Classic, so this is the phone's own addition: car head units, OBD dongles, dashcams and
 * other always-discoverable devices, with their friendly name and device class.
 * Receive-only in effect: a standard inquiry + name request, which a discoverable device answers by design. No
 * connection, pairing or service query. The Bluetooth permissions come from the BLE plugin's initialize().
 * Events: "found" {mac, name, cls, major, rssi} (again with the name when it arrives later), "done" {count}.
 */
@CapacitorPlugin(name = "CfloClassic")
public class CfloClassicPlugin extends Plugin {
    private BroadcastReceiver receiver;
    private int found;

    private BluetoothAdapter adapter() {
        BluetoothManager m = (BluetoothManager) getContext().getSystemService(Context.BLUETOOTH_SERVICE);
        return m != null ? m.getAdapter() : null;
    }

    @SuppressLint("MissingPermission")
    @PluginMethod
    public void discover(PluginCall call) {
        BluetoothAdapter a = adapter();
        if (a == null || !a.isEnabled()) { call.reject("Bluetooth is off"); return; }
        listen();
        try {
            if (a.isDiscovering()) a.cancelDiscovery();
            found = 0;
            if (!a.startDiscovery()) { unlisten(); call.reject("Classic Bluetooth scan could not start"); return; }
        } catch (SecurityException e) {
            unlisten(); call.reject("Bluetooth permission missing"); return;
        }
        call.resolve();
    }

    @SuppressLint("MissingPermission")
    @PluginMethod
    public void cancel(PluginCall call) {
        BluetoothAdapter a = adapter();
        try { if (a != null && a.isDiscovering()) a.cancelDiscovery(); } catch (SecurityException ignored) {}
        call.resolve();
    }

    private void listen() {
        if (receiver != null) return;
        receiver = new BroadcastReceiver() {
            @Override
            public void onReceive(Context ctx, Intent in) {
                String act = in.getAction();
                if (BluetoothAdapter.ACTION_DISCOVERY_FINISHED.equals(act)) {
                    JSObject o = new JSObject();
                    o.put("count", found);
                    notifyListeners("done", o);
                    unlisten();
                    return;
                }
                BluetoothDevice d = in.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE);
                if (d == null) return;
                JSObject o = new JSObject();
                o.put("mac", d.getAddress());
                // Discovery also reports LE-only devices (type 2); the page keeps Classic (1) and dual-mode (3) ones.
                try { o.put("type", d.getType()); } catch (SecurityException ignored) {}
                String name = in.getStringExtra(BluetoothDevice.EXTRA_NAME);
                if (name == null) { try { name = d.getName(); } catch (SecurityException ignored) {} }
                if (name != null) o.put("name", name);
                if (BluetoothDevice.ACTION_FOUND.equals(act)) {
                    found++;
                    BluetoothClass c = in.getParcelableExtra(BluetoothDevice.EXTRA_CLASS);
                    if (c != null) {
                        o.put("cls", c.getDeviceClass()); o.put("major", c.getMajorDeviceClass());
                        o.put("cod", c.hashCode());   // the full 24-bit Class of Device (hashCode() returns it)
                    }
                    short rssi = in.getShortExtra(BluetoothDevice.EXTRA_RSSI, Short.MIN_VALUE);
                    if (rssi != Short.MIN_VALUE) o.put("rssi", (int) rssi);
                } else if (name == null) return;   // a name change without a name is useless
                notifyListeners("found", o);
            }
        };
        IntentFilter f = new IntentFilter();
        f.addAction(BluetoothDevice.ACTION_FOUND);
        f.addAction(BluetoothDevice.ACTION_NAME_CHANGED);
        f.addAction(BluetoothAdapter.ACTION_DISCOVERY_FINISHED);
        ContextCompat.registerReceiver(getContext(), receiver, f, ContextCompat.RECEIVER_EXPORTED);
    }

    private void unlisten() {
        if (receiver == null) return;
        try { getContext().unregisterReceiver(receiver); } catch (IllegalArgumentException ignored) {}
        receiver = null;
    }

    @Override
    protected void handleOnDestroy() { unlisten(); }
}
