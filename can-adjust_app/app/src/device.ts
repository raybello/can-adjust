// Rules (MITM) and Device settings: identity, pairing and clients, profile,
// bus configuration and auto-baud, firmware updates (GitHub Releases), the
// device log, and the simulator panel on sim builds.
import {
  Bus, compareVersions, describeRule, firmwareReleases, fromHexString, parseManifest, Profile, RELEASES_API, type Rule, RULE_PRESETS, RuleAction, RuleDir, sha256, toHex,
} from '../core/index.ts';
import type { Sources } from '../app.contract.d.ts';
import { bitrateText, client, hub, log } from './hub.ts';
import { fail, ok } from './connect.ts';

export const deviceGrants = ['net.fetch https://api.github.com', 'net.fetch https://github.com', 'net.fetch https://objects.githubusercontent.com', 'net.fetch https://release-assets.githubusercontent.com'];

const asRule = (r: Omit<Rule, '$typeName' | '$unknown'>) => r as unknown as Rule;
let releases: { tag: string; version: string; published: string; manifestUrl: string }[] = [];
let push = { active: false, pct: 0, msg: '' };

export const deviceSources: Pick<
  Sources,
  | 'rulesState' | 'applyPreset' | 'setDefaultAction' | 'toggleRule' | 'deleteRule' | 'addRule' | 'rulePresets'
  | 'deviceInfo' | 'pairedClients' | 'revokeClientId' | 'openPairingWindow' | 'rebootDevice' | 'factoryResetDevice' | 'setProfileTo'
  | 'busSettings' | 'applyBus' | 'runAutoBaud' | 'setAutoPassOn'
  | 'firmwareList' | 'updateFirmware' | 'otaProgress'
  | 'simInfo' | 'simScenario' | 'simFault'
> = {
  /* ---------------------------------------------------------------- rules */
  rulesState: async () => {
    const r = await client().rules();
    return {
      defaultAction: r.defaultAction === RuleAction.RULE_BLOCK ? 'block' : 'pass',
      rules: r.rules.map((x) => ({ id: x.id, label: x.label || `Rule ${x.id}`, text: describeRule(x), enabled: x.enabled, block: x.action === RuleAction.RULE_BLOCK, hits: x.hits })),
    };
  },
  rulePresets: () => RULE_PRESETS.map((p) => ({ id: p.id, name: p.name, description: p.description, count: p.rules.length })),
  applyPreset: async ([id]) => {
    const p = RULE_PRESETS.find((x) => x.id === id);
    if (!p) return fail('Unknown preset');
    try {
      await client().setRules({ defaultAction: p.defaultAction, rules: p.rules.map((r) => asRule({ ...r, hits: 0 })) });
      log('I', 'rules', `preset "${p.name}" applied`);
      return ok(`"${p.name}" is active.`);
    } catch (e) {
      return fail(e);
    }
  },
  setDefaultAction: async ([block]) => {
    try {
      const c = client();
      const r = await c.rules();
      await c.setRules({ defaultAction: block ? RuleAction.RULE_BLOCK : RuleAction.RULE_PASS, rules: r.rules });
      return ok();
    } catch (e) {
      return fail(e);
    }
  },
  toggleRule: async ([id, on]) => {
    try {
      const c = client();
      const r = await c.rules();
      await c.setRules({ defaultAction: r.defaultAction, rules: r.rules.map((x) => (x.id === id ? asRule({ ...x, enabled: on }) : x)) });
      return ok();
    } catch (e) {
      return fail(e);
    }
  },
  deleteRule: async ([id]) => {
    try {
      const c = client();
      const r = await c.rules();
      await c.setRules({ defaultAction: r.defaultAction, rules: r.rules.filter((x) => x.id !== id) });
      return ok();
    } catch (e) {
      return fail(e);
    }
  },
  addRule: async ([label, dir, block, ext, idHex, maskHex, matchPayload, isotp, offset, valueHex, pmaskHex]) => {
    const canId = parseInt(idHex || '0', 16), mask = parseInt(maskHex || (ext ? '1FFFFFFF' : '7FF'), 16);
    if (Number.isNaN(canId) || Number.isNaN(mask)) return fail('ID and mask are hexadecimal.');
    if (canId > (ext ? 0x1fffffff : 0x7ff)) return fail(ext ? 'A 29-bit ID is at most 1FFFFFFF.' : 'An 11-bit ID is at most 7FF.');
    try {
      const c = client();
      const r = await c.rules();
      const id = Math.max(0, ...r.rules.map((x) => x.id)) + 1;
      const rule = asRule({
        id, label: label.trim() || `Rule ${id}`, dir: dir === 'v2t' ? RuleDir.DIR_V2T : dir === 't2v' ? RuleDir.DIR_T2V : RuleDir.DIR_BOTH, action: block ? RuleAction.RULE_BLOCK : RuleAction.RULE_PASS,
        enabled: true, ext, canId, mask, matchPayload, isotpOffset: isotp, payloadOffset: offset, payloadValue: parseInt(valueHex || '0', 16) || 0, payloadMask: parseInt(pmaskHex || 'FF', 16) || 0, hits: 0,
      });
      await c.setRules({ defaultAction: r.defaultAction, rules: [...r.rules, rule] });
      return ok(`Added: ${describeRule(rule)}`);
    } catch (e) {
      return fail(e);
    }
  },

  /* ---------------------------------------------------------------- device */
  deviceInfo: async () => {
    const s = await client().status();
    hub.status = s;
    const conn = hub.conn!;
    return [
      { k: 'Device ID', v: conn.deviceId },
      { k: 'Firmware', v: `${s.fwVersion || conn.fw} (${conn.variant})` },
      { k: 'Uptime', v: `${Math.floor(s.uptimeS / 3600)} h ${Math.floor((s.uptimeS % 3600) / 60)} min` },
      { k: 'Heap free', v: `${Math.round(s.heapFree / 1024)} KB` },
      { k: 'PSRAM free', v: `${Math.round(s.psramFree / 1024)} KB` },
      { k: 'Storage', v: s.storageTotal ? `${Math.round(s.storageUsed / 1024)} / ${Math.round(s.storageTotal / 1024)} KB` : '—' },
      { k: 'Clients connected', v: String(s.clientsConnected) },
      { k: 'IDs tracked', v: String(s.idsTracked) },
      { k: 'Frames dropped', v: String(s.framesDropped) },
      { k: 'Wi-Fi', v: s.wifiConnected ? `${s.ssid} · ${s.ip}` : 'not connected' },
    ];
  },
  pairedClients: async () => {
    const r = await client().clients();
    return r.clients.map((c) => ({ id: toHex(c.clientId), name: c.name || 'unnamed client', connected: c.connected }));
  },
  revokeClientId: async ([id]) => {
    try {
      await client().revoke(fromHexString(id));
      return ok('Revoked. That app must pair again.');
    } catch (e) {
      return fail(e);
    }
  },
  openPairingWindow: async () => {
    try {
      await client().openPairing(120);
      return ok('The pairing window is open for 2 minutes. Pair the other phone or computer now.');
    } catch (e) {
      return fail(e);
    }
  },
  rebootDevice: async () => {
    try {
      await client().reboot();
      return ok('Rebooting. Reconnect in a few seconds.');
    } catch (e) {
      return fail(e);
    }
  },
  factoryResetDevice: async () => {
    try {
      await client().request({ case: 'factoryReset', value: {} });
      return ok('Factory reset. Every pairing, network and routine is erased; pair again.');
    } catch (e) {
      return fail(e);
    }
  },
  setProfileTo: async ([p]) => {
    try {
      await client().setProfile(p === 'bt-only' ? Profile.BT_ONLY : Profile.CONNECTED);
      if (hub.conn) hub.conn.profile = p === 'bt-only' ? Profile.BT_ONLY : Profile.CONNECTED;
      return ok(p === 'bt-only' ? 'Bluetooth-only: the Wi-Fi radio stays off.' : 'Connected: the device may use Wi-Fi.');
    } catch (e) {
      return fail(e);
    }
  },

  /* ---------------------------------------------------------------- bus */
  busSettings: async () => {
    const r = await client().busConfig();
    return {
      autoPass: r.autoPass,
      buses: r.buses.map((b) => ({ bus: b.bus, name: b.bus === Bus.TOOL ? 'CAN2 · scan tool' : 'CAN1 · vehicle', nominal: b.nominalBps, data: b.dataBps, fd: b.fd, autoBaud: b.autoBaud, termination: b.termination, text: `${bitrateText(b.nominalBps)}${b.fd ? ` / ${bitrateText(b.dataBps)} FD` : ''}` })),
    };
  },
  applyBus: async ([bus, nominal, data, fd, termination]) => {
    try {
      await client().setBusConfig({ bus: bus as Bus, nominalBps: nominal, dataBps: data, fd, termination });
      log('I', 'bus', `${bus ? 'CAN2' : 'CAN1'} → ${bitrateText(nominal)}${fd ? ` / ${bitrateText(data)} FD` : ''}`);
      return ok('Applied.');
    } catch (e) {
      return fail(e);
    }
  },
  runAutoBaud: async ([bus]) => {
    try {
      const r = await client().autoBaud(bus as Bus);
      return r.found ? ok(`Found ${bitrateText(r.nominalBps)}${r.fd ? ` / ${bitrateText(r.dataBps)} FD` : ''}.`) : fail('No traffic at any supported rate. Is the bus active (ignition on)?');
    } catch (e) {
      return fail(e);
    }
  },
  setAutoPassOn: async ([on]) => {
    try {
      await client().setAutoPass(on);
      return ok();
    } catch (e) {
      return fail(e);
    }
  },

  /* ---------------------------------------------------------------- firmware */
  firmwareList: async () => {
    const r = await fetch(`${RELEASES_API}?per_page=20`, { headers: { Accept: 'application/vnd.github+json' }, exactTimeout: 15000 });
    if (!r.ok) throw new Error(`GitHub: HTTP ${r.status}`);
    releases = firmwareReleases(await r.json());
    const current = hub.conn?.fw ?? '';
    return releases.slice(0, 8).map((x) => ({ tag: x.tag, version: x.version, published: x.published.slice(0, 10), newer: !!current && compareVersions(x.version, current) > 0, current: !!current && compareVersions(x.version, current) === 0 }));
  },
  updateFirmware: async ([tag, how]) => {
    const conn = hub.conn;
    if (!conn || conn.link !== 'ready') return fail('Connect the device first.');
    const rel = releases.find((x) => x.tag === tag);
    if (!rel) return fail('Refresh the release list first.');
    if (conn.variant === 'host') return fail('The host simulator does not take firmware images.');
    try {
      const m = parseManifest(await (await fetch(rel.manifestUrl, { exactTimeout: 20000 })).text());
      const v = m.variants[conn.variant];
      if (!v) return fail(`Release ${rel.version} has no "${conn.variant}" image.`);
      if (how === 'pull') {
        await client().otaPull(v.url, v.size, fromHexString(v.sha256), fromHexString(v.signature), v.version);
        log('I', 'ota', `device downloading ${v.version}`);
        return ok(`The device is downloading ${v.version} from GitHub. It verifies the signature, then reboots.`);
      }
      push = { active: true, pct: 0, msg: `Downloading ${v.version}…` };
      const image = new Uint8Array(await (await fetch(v.url, { exactTimeout: 120000 })).arrayBuffer());
      if (image.length !== v.size || toHex(sha256(image)) !== v.sha256) throw new Error('the download does not match the manifest (size / SHA-256)');
      push.msg = `Sending ${v.version} to the device…`;
      const r = await client().otaPush(image, fromHexString(v.sha256), fromHexString(v.signature), v.version, (pct) => (push.pct = pct));
      push = { active: false, pct: 100, msg: r.msg || 'Verified. The device reboots into the new firmware.' };
      log('I', 'ota', `pushed ${v.version}: ${r.msg}`);
      return ok(push.msg);
    } catch (e) {
      push = { active: false, pct: 0, msg: String((e as Error).message ?? e) };
      return fail(e);
    }
  },
  otaProgress: () => ({ active: push.active || hub.ota.active, pct: push.active ? push.pct : hub.ota.progress, msg: push.active ? push.msg : hub.ota.msg || hub.ota.state || push.msg }),

  /* ---------------------------------------------------------------- simulator */
  simInfo: async () => {
    const r = await client().sim();
    return { status: r.status, scenarios: r.scenarios };
  },
  simScenario: async ([name]) => {
    try {
      await client().sim({ scenario: name });
      hub.model.clear();
      return ok(`Scenario ${name}`);
    } catch (e) {
      return fail(e);
    }
  },
  simFault: async ([spec]) => {
    try {
      await client().sim({ fault: spec });
      return ok(`Fault: ${spec}`);
    } catch (e) {
      return fail(e);
    }
  },
};
