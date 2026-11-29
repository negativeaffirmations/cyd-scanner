package io.github.negativeaffirmations.cointelflo;

import android.os.Bundle;

import com.getcapacitor.BridgeActivity;

public class MainActivity extends BridgeActivity {
    @Override
    public void onCreate(Bundle savedInstanceState) {
        registerPlugin(CfloFilesPlugin.class);   // app's own plugin: saves downloads to Download/COINTEL-FLO/
        registerPlugin(CfloNotifyPlugin.class);  // alert sounds, vibration patterns, lock-screen visibility
        registerPlugin(CfloBgPlugin.class);      // stage 2: foreground service, native GPS, background heartbeat
        registerPlugin(CfloClassicPlugin.class); // Phone page: user-started Classic Bluetooth discovery
        registerPlugin(CfloWifiPlugin.class);    // Phone page: passive Wi-Fi (reads Android's cached scan results)
        super.onCreate(savedInstanceState);
    }
}
