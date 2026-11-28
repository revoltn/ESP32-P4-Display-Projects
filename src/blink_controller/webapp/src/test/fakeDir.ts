// An in-memory stand-in for the File System Access API's directory handle (what showDirectoryPicker returns).

import type { DirHandleLike, FileHandleLike, WritableLike } from '../lib/export';

function toBytes(data: BufferSource | Blob | string): Uint8Array {
  if (typeof data === 'string') return new TextEncoder().encode(data);
  if (data instanceof Uint8Array) return data;
  if (ArrayBuffer.isView(data)) return new Uint8Array(data.buffer, data.byteOffset, data.byteLength);
  if (data instanceof ArrayBuffer) return new Uint8Array(data);
  throw new Error('Blob writes are not used');
}

export class FakeDir implements DirHandleLike {
  dirs = new Map<string, FakeDir>();
  files = new Map<string, Uint8Array>();
  /** Every file opened for writing, in order. */
  opened: string[] = [];

  async getDirectoryHandle(name: string, options: { create?: boolean } = {}): Promise<FakeDir> {
    let d = this.dirs.get(name);
    if (!d) {
      if (!options.create) throw new DOMException(name, 'NotFoundError');
      d = new FakeDir();
      d.opened = this.opened;
      this.dirs.set(name, d);
    }
    return d;
  }

  async getFileHandle(name: string, options: { create?: boolean } = {}): Promise<FileHandleLike> {
    if (!this.files.has(name)) {
      if (!options.create) throw new DOMException(name, 'NotFoundError');
      this.files.set(name, new Uint8Array());
    }
    return {
      getFile: async () => ({ size: this.files.get(name)!.length }),
      createWritable: async (): Promise<WritableLike> => {
        this.opened.push(name);
        const chunks: Uint8Array[] = [];
        return {
          write: async (data) => {
            chunks.push(toBytes(data));
          },
          close: async () => {
            const out = new Uint8Array(chunks.reduce((n, c) => n + c.length, 0));
            let at = 0;
            for (const c of chunks) {
              out.set(c, at);
              at += c.length;
            }
            this.files.set(name, out); // as the browser does: the file changes only on close
          },
          abort: async () => undefined,
        };
      },
    };
  }

  /** A file by its path, e.g. "front/2026-11-28/07-02-03_person.mp4". */
  file(path: string): Uint8Array | undefined {
    const parts = path.split('/');
    const name = parts.pop()!;
    let d: FakeDir | undefined = this;
    for (const p of parts) d = d?.dirs.get(p);
    return d?.files.get(name);
  }
}
