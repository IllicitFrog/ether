// Contacts spaces: address-book cards with federation account links.

import { asArr, asObj, req } from './core';

export interface LinkedAccount {
  id: string;
  username: string;
  domain: string;
  handle: string;
  presence: string;
}

export interface Contact {
  id: string;
  name: string;
  organization: string;
  emails: string[];
  phones: string[];
  address: string;
  birthday: string;
  notes: string;
  linked: LinkedAccount | null;
  author: string;
  created_at: string;
  can_edit: boolean;
  can_delete: boolean;
}

export interface ContactInput {
  name: string;
  organization: string;
  emails: string[];
  phones: string[];
  address: string;
  birthday: string;
  notes: string;
  linked_user_id?: string | null;
}

function linkedAccount(o: Record<string, unknown>): LinkedAccount {
  return {
    id: String(o.id ?? ''),
    username: String(o.username ?? ''),
    domain: String(o.domain ?? ''),
    handle: String(o.handle ?? ''),
    presence: o.presence === 'online' || o.presence === 'away' ? o.presence : '',
  };
}

function contact(value: unknown): Contact {
  const o = asObj(value);
  const linked = o.linked == null || typeof o.linked !== 'object'
    ? null
    : linkedAccount(asObj(o.linked));
  return linked && linked.id !== ''
    ? { ...contactFields(o), linked }
    : { ...contactFields(o), linked: null };
}

function contactFields(o: Record<string, unknown>): Omit<Contact, 'linked'> {
  return {
    id: String(o.id ?? ''),
    name: String(o.name ?? ''),
    organization: String(o.organization ?? ''),
    emails: asArr(o.emails).map((e) => String(e ?? '')),
    phones: asArr(o.phones).map((p) => String(p ?? '')),
    address: String(o.address ?? ''),
    birthday: String(o.birthday ?? ''),
    notes: String(o.notes ?? ''),
    author: String(o.author ?? ''),
    created_at: String(o.created_at ?? ''),
    can_edit: o.can_edit === true,
    can_delete: o.can_delete === true,
  };
}

function contactPayload(input: ContactInput): Record<string, unknown> {
  return {
    name: input.name,
    organization: input.organization,
    emails: input.emails,
    phones: input.phones,
    address: input.address,
    birthday: input.birthday,
    notes: input.notes,
    linked_user_id: input.linked_user_id ?? null,
  };
}

export const contactsApi = {
  async listContacts(spaceId: string, q = ''): Promise<Contact[]> {
    const params = new URLSearchParams();
    if (q) params.set('q', q);
    const suffix = params.toString() ? `?${params.toString()}` : '';
    return asArr(await req('GET', `/api/v1/spaces/${spaceId}/contacts${suffix}`)).map((v) =>
      contact(v));
  },
  async createContact(spaceId: string, input: ContactInput): Promise<Contact> {
    const o = asObj(await req('POST', `/api/v1/spaces/${spaceId}/contacts`, contactPayload(input)));
    return contact(asObj(o));
  },
  async updateContact(spaceId: string, contactId: string, input: ContactInput): Promise<Contact> {
    const o = asObj(
      await req('PUT', `/api/v1/spaces/${spaceId}/contacts/${contactId}`, contactPayload(input)),
    );
    return contact(asObj(o));
  },
  async deleteContact(spaceId: string, contactId: string): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${spaceId}/contacts/${contactId}`);
  },
};
