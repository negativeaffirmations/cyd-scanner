package io.github.negativeaffirmations.cointelflo;

import android.annotation.SuppressLint;
import android.content.Context;
import android.net.wifi.ScanResult;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.os.SystemClock;

import com.getcapacitor.JSArray;
import com.getcapacitor.JSObject;
import com.getcapacitor.Plugin;
import com.getcapacitor.PluginCall;
import com.getcapacitor.PluginMethod;
import com.getcapacitor.annotation.CapacitorPlugin;

import java.util.List;

/**
 * Passive Wi-Fi for the Phone page: reads the Wi-Fi scan results Android already holds (its own periodic scans and any
 * other app's). This plugin never starts a scan, so it transmits nothing; it only copies the cache. Needs location on
 * (ACCESS_FINE_LOCATION, already granted for the app's GPS) and ACCESS_WIFI_STATE.
 * results() -> {ok, items:[{bssid, ssid, rssi, freq, ageMs, sec}]}; ageMs = how long ago Android heard that AP.
 */
@CapacitorPlugin(name = "CfloWifi")
public class CfloWifiPlugin extends Plugin {
    @SuppressLint("MissingPermission")
    @PluginMethod
    public void results(PluginCall call) {
        JSObject out = new JSObject();
        JSArray items = new JSArray();
        try {
            WifiManager wm = (WifiManager) getContext().getApplicationContext().getSystemService(Context.WIFI_SERVICE);
            List<ScanResult> list = wm != null ? wm.getScanResults() : null;
            long nowUs = SystemClock.elapsedRealtime() * 1000L;
            if (list != null) for (ScanResult r : list) {
                JSObject o = new JSObject();
                o.put("bssid", r.BSSID);
                String ssid = "";
                if (Build.VERSION.SDK_INT >= 33 && r.getWifiSsid() != null) {
                    ssid = r.getWifiSsid().toString();
                    if (ssid.length() >= 2 && ssid.startsWith("\"") && ssid.endsWith("\"")) ssid = ssid.substring(1, ssid.length() - 1);
                    else if (ssid.startsWith("<unknown")) ssid = "";
                } else if (r.SSID != null) ssid = r.SSID;
                o.put("ssid", ssid);
                o.put("rssi", r.level);
                o.put("freq", r.frequency);
                o.put("ageMs", Math.max(0L, (nowUs - r.timestamp) / 1000L));
                o.put("sec", r.capabilities != null ? r.capabilities : "");
                items.put(o);
            }
            out.put("ok", true);
        } catch (SecurityException e) {
            out.put("ok", false);
            out.put("error", "permission");
        }
        out.put("items", items);
        call.resolve(out);
    }
}
