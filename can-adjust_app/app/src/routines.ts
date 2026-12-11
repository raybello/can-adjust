// Functions (routines on the device, per vehicle) and the Learn wizard:
// record a scan tool's procedure, analyze it into steps, edit, compile to
// RTN1, upload; sign/verify .cadj packages; browse the community catalog.
import {
  analyze, buildPackage, classifyRoutineSafety, decodeBatch, toCandump, type CadjPackage, CATALOG_BASE, compile, describe, flagText, FLAG, type Frame, fromHex, Mode, newAuthorKey, parseCatalog,
  readHeader, type RoutineSource, sha256, type Step, SYSTEMS, type SystemName, toHex, verifyPackage,
} from '../core/index.ts';
import type { Sources, Store, Storage } from '../app.contract.d.ts';
import { client, hub, log, setLearnSink } from './hub.ts';
import { fail, ok } from './connect.ts';
import { readJson, writeText } from './files.ts';

export const routineGrants = ['net.fetch https://raw.githubusercontent.com'];
const LIB = 'app:/data/routines';
const EXPORTS = 'app:/data/exports';

/* ------------------------------------------------------------------ helpers */
function flagChips(flags: number): string[] {
  return flagText(flags);
}
const b64 = (d: Uint8Array) => btoa(String.fromCharCode(...d));
const hexUuid = (u: Uint8Array) => toHex(u);

function authorKey(store: Store): { secret: Uint8Array; pub: Uint8Array } {
  const saved = store.get('author-key');
  if (saved) {
    const k = JSON.parse(saved) as { secret: string; pub: string };
    return { secret: fromHex(k.secret), pub: fromHex(k.pub) };
  }
  const k = newAuthorKey();
  store.set('author-key', JSON.stringify({ secret: toHex(k.secret), pub: toHex(k.pub) }));
  return k;
}

/* ------------------------------------------------------------------ learn session (module state) */
const learn = {
  recording: false,
  frames: [] as Frame[],
  steps: [] as Step[],
  flags: 0,
  notes: [] as string[],
  name: '',
  system: 'ABS' as SystemName,
  vin: '',
  imported: undefined as undefined | { pkg: CadjPackage; manifest: ReturnType<typeof verifyPackage>['manifest']; image: Uint8Array },
};

function stepText(s: Step): { op: string; text: string; detail: string } {
  switch (s.op) {
    case 'req':
      return { op: 'Request', text: describe(fromHex(s.data)), detail: `${s.target.tx.toString(16).toUpperCase()} ← ${s.data}${s.expect ? ` expect ${s.expect.data}` : ''}${s.allowNrc ? ' (negative reply allowed)' : ''}` };
    case 'poll':
      return { op: 'Poll', text: `Repeat ${describe(fromHex(s.data))} until it reports done`, detail: `every ${s.intervalMs} ms, up to ${s.max}× until ${s.until.data}` };
    case 'wait':
      return { op: 'Wait', text: `${s.ms} ms`, detail: 'pacing like the original tool' };
    case 'tp_start':
      return { op: 'Tester present', text: 'Keep the session alive', detail: `every ${s.intervalMs} ms to ${s.target.tx.toString(16).toUpperCase()}` };
    case 'tp_stop':
      return { op: 'Tester present', text: 'Stop', detail: '' };
    case 'prompt':
      return { op: 'Prompt', text: s.text, detail: (s.choices ?? ['Continue', 'Cancel']).join(' / ') };
    case 'progress':
      return { op: 'Progress', text: s.text, detail: `${s.pct} %` };
    case 'security_gate':
      return { op: 'Security access', text: s.text, detail: 'the routine stops here: the seed changes every time' };
    case 'cleanup':
      return { op: 'Cleanup', text: 'Return the module to its default session on exit', detail: s.target.tx.toString(16).toUpperCase() };
    case 'raw':
      return { op: 'Frame', text: `${s.id.toString(16).toUpperCase()} ${s.data}`, detail: '' };
    case 'result':
      return { op: 'Result', text: s.text, detail: s.ok ? 'success' : 'failure' };
  }
}

/* ------------------------------------------------------------------ sources */
export const routineSources: Pick<
  Sources,
  | 'deviceVehicles' | 'deviceRoutines' | 'runRoutineOn' | 'answerPrompt' | 'abortRun' | 'deleteRoutineOn' | 'exportRoutine'
  | 'learnState' | 'learnStart' | 'learnStop' | 'learnSimTool' | 'learnEdit' | 'learnRemove' | 'learnSave' | 'learnReset'
  | 'importPackage' | 'installImported' | 'catalogList' | 'catalogInstall'
> = {
  /* -------------------------------------------------------------- functions */
  deviceVehicles: async ([_seq]) => {
    const r = await client().vehicles();
    return r.vehicles.map((v) => ({ vin: v.vin, routines: v.routines }));
  },

  deviceRoutines: async ([vin], _store, storage) => {
    if (!vin) return [];
    const r = await client().routines(vin);
    const local = await readJson<Record<string, string>>(storage, `${LIB}/index.json`, {});
    return r.routines.map((x) => {
      const system = SYSTEMS[x.system] ?? 'OTHER';
      const safety = classifyRoutineSafety({ name: x.name, system, flags: x.flags });
      return {
        uuid: hexUuid(x.uuid), name: x.name, system, flags: flagChips(x.flags), security: safety.securityAccess,
        modifies: safety.modifiesVehicle, safetyCritical: safety.safetyCritical, size: x.size, vin: x.vin || vin, local: !!local[hexUuid(x.uuid)],
      };
    });
  },

  runRoutineOn: async ([vin, uuid, skipVin]) => {
    try {
      const c = client();
      if (hub.mode !== Mode.SCANNER && hub.mode !== Mode.ROUTINE) await c.setMode(Mode.SCANNER);
      hub.routine = { active: true, state: 'running', step: 0, progress: 0, text: 'Starting…', choices: [], result: '', ok: false };
      await c.runRoutine(vin, fromHex(uuid), skipVin);
      log('I', 'routine', `run ${uuid.slice(0, 8)} on ${vin}`);
      return ok('Running');
    } catch (e) {
      hub.routine = { ...hub.routine, active: false, state: 'failed', result: String((e as Error).message ?? e) };
      return fail(e);
    }
  },

  answerPrompt: async ([choice]) => {
    try {
      await client().routineInput(choice);
      return ok();
    } catch (e) {
      return fail(e);
    }
  },

  abortRun: async () => {
    try {
      await client().abortRoutine();
      log('W', 'routine', 'abort requested; modules return to their default session');
      return ok('Aborting. The device stops tester present and returns every module it touched to its default session.');
    } catch (e) {
      return fail(e);
    }
  },

  deleteRoutineOn: async ([vin, uuid]) => {
    try {
      await client().deleteRoutine(vin, fromHex(uuid));
      return ok('Deleted from the device.');
    } catch (e) {
      return fail(e);
    }
  },

  exportRoutine: async ([vin, uuid], store, storage) => {
    try {
      const local = await readJson<Record<string, string>>(storage, `${LIB}/index.json`, {});
      let pkgText: string;
      if (local[uuid]) pkgText = new TextDecoder().decode(await storage.fs.readFile(local[uuid]!));
      else {
        // no editable source here: package the image as it is on the device
        const image = await client().getRoutine(vin, fromHex(uuid));
        const h = readHeader(image);
        pkgText = JSON.stringify(buildPackage(image, { name: h.name, system: h.system, flags: h.flags, steps: [] }, { description: `${h.name} (exported from a device; no editable steps)`, author: 'can-adjust user', vin_pattern: vin }, authorKey(store).secret));
      }
      const name = (JSON.parse(JSON.parse(pkgText).manifest) as { name: string }).name.replace(/[^\w.-]+/g, '_');
      const path = `${EXPORTS}/${name}.cadj`;
      await writeText(storage, path, pkgText);
      return ok(path);
    } catch (e) {
      return fail(e);
    }
  },

  /* -------------------------------------------------------------- learn */
  learnState: ([_tick]) => {
    const flags = learn.flags;
    return {
      recording: learn.recording,
      frames: learn.frames.length,
      messages: learn.recording ? 0 : learn.steps.length,
      flags: flagChips(flags),
      security: (flags & FLAG.SECURITY_ACCESS) !== 0,
      modifies: (flags & FLAG.MODIFIES_VEHICLE) !== 0,
      notes: learn.notes,
      steps: learn.steps.map((s, i) => ({ index: i, ...stepText(s), editable: s.op === 'prompt' || s.op === 'wait', value: s.op === 'prompt' ? s.text : s.op === 'wait' ? String(s.ms) : '' })),
      imported: learn.imported ? `${learn.imported.manifest.name} · ${learn.imported.manifest.system} · by ${learn.imported.manifest.author}` : '',
      importedFlags: learn.imported ? flagChips(learn.imported.manifest.flags) : [],
      importedDescription: learn.imported?.manifest.description ?? '',
    };
  },

  learnStart: async ([name, system, vin]) => {
    try {
      const c = client();
      learn.frames = [];
      learn.steps = [];
      learn.flags = 0;
      learn.notes = [];
      learn.name = name.trim() || 'New routine';
      learn.system = (SYSTEMS as readonly string[]).includes(system) ? (system as SystemName) : 'OTHER';
      learn.vin = vin.trim();
      setLearnSink((f) => learn.frames.push(...f));
      await c.setMode(Mode.LEARN);
      await c.subscribe({ frames: hub.streaming, idStats: true, statsHz: 5, deviceLog: true, learn: true });
      learn.recording = true;
      log('I', 'learn', `recording "${learn.name}"`);
      return ok('Recording. Perform the procedure with the scan tool now.');
    } catch (e) {
      return fail(e);
    }
  },

  learnSimTool: async ([script]) => {
    try {
      await client().sim({ toolScript: script });
      return ok(`The simulated scan tool is running "${script}".`);
    } catch (e) {
      return fail(e);
    }
  },

  learnStop: async () => {
    try {
      const c = client();
      // collect anything the device buffered
      for (let i = 0; i < 20; i++) {
        const b = await c.learnFetch(500);
        if (!b.records.length) break;
        learn.frames.push(...decodeBatch(b));
      }
      learn.recording = false;
      setLearnSink(undefined);
      await c.subscribe({ frames: hub.streaming, idStats: true, statsHz: 5, deviceLog: true });
      await c.setMode(Mode.PASS_THROUGH);
      const a = analyze(learn.frames);
      learn.steps = a.steps;
      learn.flags = a.flags;
      learn.notes = a.warnings;
      log('I', 'learn', `${learn.frames.length} frames → ${a.steps.length} steps`);
      return learn.steps.length ? ok(`${learn.frames.length} frames became ${a.steps.length} steps.`) : fail('No diagnostic requests were recorded. Did the scan tool talk while recording?');
    } catch (e) {
      learn.recording = false;
      return fail(e);
    }
  },

  learnEdit: ([index, value]) => {
    const s = learn.steps[index];
    if (!s) return fail('No such step.');
    if (s.op === 'prompt') s.text = value;
    else if (s.op === 'wait') s.ms = Math.max(0, Math.min(600_000, Math.round(Number(value) || 0)));
    return ok();
  },

  learnRemove: ([index]) => {
    learn.steps.splice(index, 1);
    return ok();
  },

  learnReset: () => {
    learn.frames = [];
    learn.steps = [];
    learn.flags = 0;
    learn.imported = undefined;
    return ok();
  },

  learnSave: async ([description, author, vinPattern], store, storage) => {
    try {
      if (!learn.steps.length) return fail('Nothing to save.');
      const src: RoutineSource = { name: learn.name, system: learn.system, vin: vinPattern.trim() || undefined, flags: learn.flags, steps: learn.steps };
      const image = compile(src);
      let vin = learn.vin || hub.status?.vin || '';
      if (!vin) vin = await client().readVin().then((r) => r.vin, () => '');
      if (!vin) return fail('Could not read the VIN. Enter it in step 1: routines are stored per vehicle.');
      await client().putRoutine(vin, image);
      const pkg = buildPackage(image, src, { description: description.trim() || learn.name, author: author.trim() || 'can-adjust user', vin_pattern: src.vin }, authorKey(store).secret, toCandump(learn.frames));
      const uuid = toHex(image.slice(12, 28));
      const path = `${LIB}/${uuid}.cadj`;
      await writeText(storage, path, JSON.stringify(pkg));
      const idx = await readJson<Record<string, string>>(storage, `${LIB}/index.json`, {});
      idx[uuid] = path;
      await writeText(storage, `${LIB}/index.json`, JSON.stringify(idx));
      log('I', 'learn', `saved "${learn.name}" (${image.length} B) for ${vin}`);
      return ok(`Saved "${learn.name}" to the device for ${vin}. Find it under Functions → ${learn.system}.`);
    } catch (e) {
      return fail(e);
    }
  },

  /* -------------------------------------------------------------- packages + catalog */
  importPackage: async ([path], _store, storage) => {
    try {
      const pkg = JSON.parse(new TextDecoder().decode(await storage.fs.readFile(path))) as CadjPackage;
      const v = verifyPackage(pkg);
      learn.imported = { pkg, manifest: v.manifest, image: v.image };
      return ok(`Signature verified: ${v.manifest.name} by ${v.manifest.author} (key ${v.authorKey.slice(0, 12)}…).`);
    } catch (e) {
      learn.imported = undefined;
      return fail(`Not installed: ${(e as Error).message ?? e}`);
    }
  },

  installImported: async ([vin]) => {
    const imp = learn.imported;
    if (!imp) return fail('Import a package first.');
    const target = vin.trim() || hub.status?.vin || '';
    if (!target) return fail('Enter the VIN to store it under (or read it in the Scanner).');
    try {
      await client().putRoutine(target, imp.image);
      return ok(`Installed "${imp.manifest.name}" for ${target}.`);
    } catch (e) {
      return fail(e);
    }
  },

  catalogList: async () => {
    const r = await fetch(`${CATALOG_BASE}index.json`, { exactTimeout: 15000 });
    if (!r.ok) throw new Error(`catalog: HTTP ${r.status}`);
    return parseCatalog(await r.text()).map((x) => ({
      path: x.path, uuid: x.uuid, name: x.name, system: x.system, description: x.description, vehicle: [x.make, x.model, x.years].filter(Boolean).join(' ') || x.vin_pattern || '',
      author: x.author, verified: x.verified, sha: x.sha256, security: x.security_access, modifies: x.modifies_vehicle, flags: flagChips(x.flags),
    }));
  },

  catalogInstall: async ([path, sha, vin]) => {
    try {
      const r = await fetch(`${CATALOG_BASE}${path}`, { exactTimeout: 15000 });
      const raw = new Uint8Array(await r.arrayBuffer());
      if (sha && toHex(sha256(raw)) !== sha) return fail('The download does not match the catalog index (sha256).');
      const pkg = JSON.parse(new TextDecoder().decode(raw)) as CadjPackage;
      const v = verifyPackage(pkg);
      learn.imported = { pkg, manifest: v.manifest, image: v.image };
      const target = vin.trim() || hub.status?.vin || '';
      if (!target) return ok(`Verified "${v.manifest.name}". Read the VIN, then press Install.`);
      await client().putRoutine(target, v.image);
      return ok(`Installed "${v.manifest.name}" for ${target}.`);
    } catch (e) {
      return fail(e);
    }
  },
};

export { b64 };
export type { Storage };
