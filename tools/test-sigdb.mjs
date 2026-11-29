// Tests for the phone-side signature scoring (webapp/js/analysis/sigdb.js), against the firmware seed.
//   node tools/test-sigdb.mjs
import { execFileSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';
import { dirname, join } from 'node:path';
const here = dirname(fileURLToPath(import.meta.url));
const { score, category, CAT, F, uuidKey, bgFilter } = await import('../webapp/js/analysis/sigdb.js');

let fails = 0;
function eq(name, got, want){
  const ok = JSON.stringify(got) === JSON.stringify(want);
  console.log((ok ? 'PASS ' : 'FAIL ') + name + (ok ? '' : `: got ${JSON.stringify(got)}, want ${JSON.stringify(want)}`));
  if(!ok) fails++;
}
const ble = o => Object.assign({ src:'BLE', mac:'5A:00:00:00:00:01', name:'', uuids:[], cid:0, flags:0 }, o);
const run = (d, following) => { const s = score(d); return [s.score, s.tier, s.flagLabel || s.label, category(d, s, following)]; };

eq('uuidKey 16-bit', uuidKey('FFFA'), '0000fffa00001000800000805f9b34fb');
eq('uuidKey 128-bit dashed', uuidKey('0000FFFA-0000-1000-8000-00805F9B34FB'), '0000fffa00001000800000805f9b34fb');
eq('nothing', run(ble({})), [0, 0, '', CAT.NONE]);
eq('Flock GATT uuid -> suspect Flock', run(ble({ uuids:['e8ccbb38-9532-46a8-9fe5-1814df172e6f'] })), [60, 1, 'Flock GATT', CAT.FLOCK]);
eq('Penguin- name -> suspect Flock', run(ble({ name:'Penguin-1234' })), [50, 1, 'Flock Penguin', CAT.FLOCK]);
eq('Apple company id -> label only, Other', run(ble({ cid:0x004C })), [15, 0, 'Apple', CAT.OTHER]);
eq('Flipper cid + name -> confirmed', run(ble({ cid:0x0E29, name:'Flipper Zero' })), [110, 3, 'Flipper', CAT.FLIPPER]);
eq('Tile uuid, not following -> no category', run(ble({ uuids:['FEED'] })), [70, 2, 'Tile', CAT.NONE]);
eq('Tile uuid, following -> Tracker', run(ble({ uuids:['FEED'] }), true), [70, 2, 'Tile', CAT.TRACKER]);
eq('Find My flag -> suspect floor, gated', run(ble({ flags:F.FINDMY, cid:0x004C })), [15, 1, 'Find My', CAT.NONE]);
eq('ODID flag + FFFA -> Drone', run(ble({ flags:F.ODID, uuids:['FFFA'] })), [40, 1, 'Drone RID', CAT.DRONE]);
eq('iBeacon flag -> label only', run(ble({ flags:F.IBEACON })), [0, 0, 'iBeacon', CAT.OTHER]);
eq('A-mask OUI matches BLE (Axon)', run(ble({ mac:'00:25:DF:11:22:33' })), [70, 2, 'Axon', CAT.AXON]);
eq('W-mask OUI does not match BLE (Ring)', run(ble({ mac:'CC:3B:FB:11:22:33' })), [0, 0, '', CAT.NONE]);
eq('W-mask OUI matches a 2.4 AP (Ring)', run(ble({ src:'2.4', mac:'CC:3B:FB:11:22:33' })), [70, 2, 'Ring', CAT.RING]);
eq('lowercase MAC', run(ble({ mac:'00:25:df:11:22:33' })), [70, 2, 'Axon', CAT.AXON]);

const bf = bgFilter();
eq('bg filter: Tile + Flock GATT uuids', ['0000feed-0000-1000-8000-00805f9b34fb', 'e8ccbb38-9532-46a8-9fe5-1814df172e6f'].every(u => bf.services.includes(u)), true);
eq('bg filter: Apple + Flipper company ids', [0x004C, 0x0E29].every(c => bf.manufacturerData.some(m => m.companyIdentifier === c)), true);
eq('bg filter: Remote-ID service data', bf.serviceData[0].serviceUuid, '0000fffa-0000-1000-8000-00805f9b34fb');

try{ execFileSync(process.execPath, [join(here, 'sigseed.mjs'), '--check'], { stdio:'inherit' }); }
catch(e){ fails++; }
console.log(fails ? `${fails} FAILED` : 'all passed');
process.exit(fails ? 1 : 0);
