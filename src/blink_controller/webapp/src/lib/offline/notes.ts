// The notifications this device received (the service worker writes each one; the Notifications page reads
// them, offline too). Only the newest 50 are kept.

import { all, available, del, put, STORES } from './idb';

export const NOTES_KEPT = 50;

export interface NoteRecord {
  id?: number;
  /** Epoch ms when it arrived on this device. */
  at: number;
  kind: string;
  title: string;
  body: string;
  url: string;
  event?: string;
  camera?: string;
  /** The event's time, epoch seconds. */
  ts?: number;
}

export async function addNote(note: NoteRecord, keep = NOTES_KEPT): Promise<void> {
  if (!available()) return;
  try {
    await put<NoteRecord>(STORES.notes, note);
    const rows = await all<NoteRecord>(STORES.notes);
    if (rows.length > keep) {
      rows.sort((a, b) => (a.id ?? 0) - (b.id ?? 0));
      for (const r of rows.slice(0, rows.length - keep)) if (r.id !== undefined) await del(STORES.notes, r.id);
    }
  } catch {
    // the notification is still shown; only the history misses it
  }
}

/** Newest first. */
export async function listNotes(): Promise<NoteRecord[]> {
  if (!available()) return [];
  try {
    return (await all<NoteRecord>(STORES.notes)).sort((a, b) => (b.id ?? 0) - (a.id ?? 0));
  } catch {
    return [];
  }
}
