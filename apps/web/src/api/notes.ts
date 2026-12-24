// Notes spaces: collaborative line cards.

import { asArr, asObj, req } from './core';

export interface NoteLine {
  t: string;
  a: string; // the line's author — lines keep whoever wrote them
}

export interface Note {
  id: string;
  author: string; // who created the card — never changes
  title: string;
  lines: NoteLine[];
  created_at: string;
  updated_at: string;
  edited_by: string | null; // last hand on the card, when any
  pinned: boolean;
  can_delete: boolean;
  can_edit: boolean;
  can_pin: boolean;
}

function note(value: unknown): Note {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    author: String(o.author ?? ''),
    title: String(o.title ?? ''),
    lines: asArr(o.lines ?? []).map((v) => {
      const line = asObj(v);
      return { t: String(line.t ?? ''), a: String(line.a ?? '') };
    }),
    created_at: String(o.created_at ?? ''),
    updated_at: String(o.updated_at ?? ''),
    edited_by: o.edited_by == null || o.edited_by === '' ? null : String(o.edited_by),
    pinned: Boolean(o.pinned),
    can_delete: Boolean(o.can_delete),
    can_edit: Boolean(o.can_edit),
    can_pin: Boolean(o.can_pin),
  };
}

export const notesApi = {
  async listNotes(spaceId: string): Promise<Note[]> {
    return asArr(await req('GET', `/api/v1/spaces/${spaceId}/notes`)).map(note);
  },
  async createNote(spaceId: string, title: string, body: string): Promise<Note> {
    return note(await req('POST', `/api/v1/spaces/${spaceId}/notes`, { title, body }));
  },
  async updateNote(spaceId: string, noteId: string, title: string, body: string): Promise<Note> {
    return note(await req('PATCH', `/api/v1/spaces/${spaceId}/notes/${noteId}`, { title, body }));
  },
  async deleteNote(spaceId: string, noteId: string): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${spaceId}/notes/${noteId}`);
  },
  // The space's owner pins note cards; pinned cards float to the top.
  async pinNote(spaceId: string, noteId: string, pinned: boolean): Promise<Note> {
    return note(await req('POST', `/api/v1/spaces/${spaceId}/notes/${noteId}/pin`, { pinned }));
  },
};
