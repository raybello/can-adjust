// can-adjust data module. Each feature answers its own sources (src/*.ts);
// all device logic is @canadjust/core, mounted as ./core (app.json).
import type { Answer, Draw, Sources } from './app.contract.d.ts';
import { connectSources } from './src/connect.ts';
import { shellSources } from './src/shell.ts';
import { dashboardSources } from './src/dashboard.ts';
import { liveSources } from './src/live.ts';
import { traceSources } from './src/trace.ts';
import { scannerGrants, scannerSources } from './src/scanner.ts';
import { routineGrants, routineSources } from './src/routines.ts';
import { deviceGrants, deviceSources } from './src/device.ts';
import { filesGrants } from './src/files.ts';
import { drawSurface, surfaces as roster } from './src/surfaces.ts';

export const grants = [
  // the device: WebSocket on the LAN (or the simulator on this computer), BLE, USB
  'net.websocket loopback',
  'net.websocket local-network',
  'net.websocket ws:',
  'device.local-network lanPurpose',
  'net.dns-sd _canadjust._tcp',
  'device.bluetooth blePurpose',
  'device.serial',
  // pairing keys and the routine author key live in the platform keychain
  'secret.keep pairings',
  'secret.keep author-key',
  ...filesGrants,
  ...scannerGrants,
  ...routineGrants,
  ...deviceGrants,
].join('\n');

const sources: Sources = {
  ...shellSources,
  ...connectSources,
  ...dashboardSources,
  ...liveSources,
  ...traceSources,
  ...scannerSources,
  ...routineSources,
  ...deviceSources,
};

export const answer: Answer = (source, args, store, storage, native) => sources[source](args, store, storage, native);

export const surfaces = roster;
export const draw: Draw = (surface, args, ctx, frame) => drawSurface(surface, args, ctx, frame);
