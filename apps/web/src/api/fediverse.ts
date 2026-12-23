// Fediverse citizen client: identity states, follows, timeline and compose.
// The playback URLs are token-gated etherd paths — media never loads from
// the remote origin (the domain is the only fingerprint we leave).

import { asArr, asObj, req } from './core';

export interface FediverseIdentity {
  enabled: boolean;
  domain: string;
  state: 'none' | 'pending' | 'approved' | 'rejected';
  id?: string;
  handle?: string;
  note?: string;
  requested_at?: string;
}

export interface FediverseFollow {
  id: string;
  remote_actor: string;
  remote_handle: string;
  state: 'pending' | 'accepted' | 'failed';
  last_error: string;
}

export interface FediverseMediaRef {
  media_id: string;
  mime: string;
  size: number;
  playback_url: string;
}

export interface FediverseTimelineItem {
  id: string;
  actor_url: string;
  actor_handle: string;
  kind: 'note' | 'announce' | 'like';
  content_html: string;
  published_at: string;
  read: boolean;
  media: FediverseMediaRef[];
}

const identity = (value: unknown): FediverseIdentity => {
  const o = asObj(value);
  const state = String(o.state ?? 'none');
  return {
    enabled: o.enabled === true,
    domain: String(o.domain ?? ''),
    state: (['none', 'pending', 'approved', 'rejected'].includes(state) ? state : 'none') as
      FediverseIdentity['state'],
    id: o.id === undefined ? undefined : String(o.id),
    handle: o.handle === undefined ? undefined : String(o.handle),
    note: o.note === undefined ? undefined : String(o.note),
    requested_at: o.requested_at === undefined ? undefined : String(o.requested_at),
  };
};

const follow = (value: unknown): FediverseFollow => {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    remote_actor: String(o.remote_actor ?? ''),
    remote_handle: String(o.remote_handle ?? ''),
    state: String(o.state ?? 'pending') as FediverseFollow['state'],
    last_error: String(o.last_error ?? ''),
  };
};

const item = (value: unknown): FediverseTimelineItem => {
  const o = asObj(value);
  const media = asArr(o.media).map((m) => {
    const mo = asObj(m);
    return {
      media_id: String(mo.media_id ?? ''),
      mime: String(mo.mime ?? ''),
      size: Number(mo.size ?? 0),
      playback_url: String(mo.playback_url ?? ''),
    };
  });
  return {
    id: String(o.id ?? ''),
    actor_url: String(o.actor_url ?? ''),
    actor_handle: String(o.actor_handle ?? ''),
    kind: String(o.kind ?? 'note') as FediverseTimelineItem['kind'],
    content_html: String(o.content_html ?? ''),
    published_at: String(o.published_at ?? ''),
    read: o.read === true,
    media,
  };
};

export const fediverseApi = {
  async identity(): Promise<FediverseIdentity> {
    return identity(await req('GET', '/api/v1/fediverse/identity'));
  },
  async requestIdentity(): Promise<FediverseIdentity> {
    return identity(await req('POST', '/api/v1/fediverse/identity'));
  },
  async listFollows(): Promise<FediverseFollow[]> {
    return asArr(await req('GET', '/api/v1/fediverse/follows')).map(follow);
  },
  async followRemote(handle: string): Promise<FediverseFollow> {
    return follow(await req('POST', '/api/v1/fediverse/follows', { handle }));
  },
  async unfollowRemote(handle: string): Promise<void> {
    await req('DELETE', `/api/v1/fediverse/follows/${encodeURIComponent(handle)}`);
  },
  async timeline(before = ''): Promise<FediverseTimelineItem[]> {
    const q = before ? `?before=${encodeURIComponent(before)}` : '';
    return asArr(await req('GET', `/api/v1/fediverse/timeline${q}`)).map(item);
  },
  async markRead(itemId: string): Promise<void> {
    await req('POST', `/api/v1/fediverse/timeline/${encodeURIComponent(itemId)}/read`);
  },
  async compose(contentHtml: string, mediaIds: string[]): Promise<string> {
    const out = asObj(
      await req('POST', '/api/v1/fediverse/compose', { content_html: contentHtml, media_ids: mediaIds }),
    );
    return String(out.object_uri ?? '');
  },
  async pendingActors(): Promise<FediverseIdentity[]> {
    return asArr(await req('GET', '/api/v1/admin/fediverse/actors?state=pending')).map(identity);
  },
  async decideActor(actorId: string, approve: boolean, note = ''): Promise<void> {
    await req('PATCH', `/api/v1/admin/fediverse/actors/${encodeURIComponent(actorId)}`, {
      state: approve ? 'approved' : 'rejected',
      note,
    });
  },
};
