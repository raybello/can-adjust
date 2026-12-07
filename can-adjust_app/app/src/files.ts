// JSON records in app files (app:/data). Storage refusals at bake time fall back to the default.
import type { Storage } from '../app.contract.d.ts';

export async function readJson<T>(storage: Storage, path: string, fallback: T): Promise<T> {
  try {
    return JSON.parse(new TextDecoder().decode(await storage.fs.readFile(path))) as T;
  } catch {
    return fallback;
  }
}

export async function writeJson(storage: Storage, path: string, value: unknown): Promise<void> {
  const dir = path.slice(0, path.lastIndexOf('/'));
  await mkdirp(storage, dir);
  await storage.fs.atomicWriteFile(path, new TextEncoder().encode(JSON.stringify(value, null, 1)));
}

export async function writeText(storage: Storage, path: string, text: string | Uint8Array): Promise<void> {
  const dir = path.slice(0, path.lastIndexOf('/'));
  await mkdirp(storage, dir);
  await storage.fs.atomicWriteFile(path, typeof text === 'string' ? new TextEncoder().encode(text) : text);
}

export const filesGrants = ['fs.read app:/data', 'fs.write app:/data', 'fs.read app:/tmp/picked'];

async function mkdirp(storage: Storage, dir: string): Promise<void> {
  const parts = dir.replace(/^app:\//, '').split('/').filter(Boolean);
  let p = 'app:/';
  for (const part of parts) {
    p += (p.endsWith('/') ? '' : '/') + part;
    await storage.fs.mkdir(p).catch(() => undefined);
  }
}
