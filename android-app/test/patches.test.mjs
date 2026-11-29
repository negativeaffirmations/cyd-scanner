// The app's patches to installed plugins (patches/, applied by patch-package on postinstall) are really in node_modules.
// A missing postinstall once shipped a release without the LE address type (2026-11-29): this fails the build instead.
import { readFileSync } from "node:fs";
const ok = (c, m) => { console.log((c ? "PASS " : "FAIL ") + m); if(!c) process.exitCode = 1; };
const pkg = JSON.parse(readFileSync(new URL("../package.json", import.meta.url), "utf8"));
ok(pkg.scripts && pkg.scripts.postinstall === "patch-package", "package.json runs patch-package on install");
const kt = readFileSync(new URL("../node_modules/@capacitor-community/bluetooth-le/android/src/main/java/com/capacitorjs/community/plugins/bluetoothle/BluetoothLe.kt", import.meta.url), "utf8");
ok(kt.includes('bleDevice.put("addressType", t)'), "bluetooth-le plugin patched: scan results carry addressType");
