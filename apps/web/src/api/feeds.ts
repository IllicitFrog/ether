// Feeds spaces: server-fetched RSS/Atom.

import { asArr, asObj, req } from './core';

export interface FeedInfo {
  id: string;
  url: string;
  title: string;
  last_error: string;
  last_fetched_at: string; // '' until the first fetch attempt
  can_edit: boolean;
}

export interface FeedItem {
  id: string;
  feed_id: string;
  feed_title: string;
  title: string;
  link: string;
  author: string;
  summary: string; // raw feed HTML — sanitize at render
  published_at: string;
  read: boolean;
}

function feedInfo(value: unknown): FeedInfo {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    url: String(o.url ?? ''),
    title: String(o.title ?? ''),
    last_error: String(o.last_error ?? ''),
    last_fetched_at: String(o.last_fetched_at ?? ''),
    can_edit: o.can_edit === true,
  };
}

function feedItem(value: unknown): FeedItem {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    feed_id: String(o.feed_id ?? ''),
    feed_title: String(o.feed_title ?? ''),
    title: String(o.title ?? ''),
    link: String(o.link ?? ''),
    author: String(o.author ?? ''),
    summary: String(o.summary ?? ''),
    published_at: String(o.published_at ?? ''),
    read: o.read === true,
  };
}

export const feedsApi = {
  // The listing carries the space-level can_edit so the add form can show
  // with zero feeds.
  async listFeeds(spaceId: string): Promise<{ feeds: FeedInfo[]; can_edit: boolean }> {
    const o = asObj(await req('GET', `/api/v1/spaces/${spaceId}/feeds`));
    return {
      feeds: asArr(o.feeds ?? []).map(feedInfo),
      can_edit: o.can_edit === true,
    };
  },
  async addFeed(spaceId: string, url: string): Promise<FeedInfo> {
    return feedInfo(await req('POST', `/api/v1/spaces/${spaceId}/feeds`, { url }));
  },
  async removeFeed(spaceId: string, feedId: string): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${spaceId}/feeds/${feedId}`);
  },
  // Fetch one feed right now; failures come back as the feed's last_error.
  async refreshFeed(spaceId: string, feedId: string): Promise<FeedInfo> {
    return feedInfo(await req('POST', `/api/v1/spaces/${spaceId}/feeds/${feedId}/refresh`));
  },
  async listFeedItems(spaceId: string, before = ''): Promise<FeedItem[]> {
    const query = before ? `?before=${encodeURIComponent(before)}` : '';
    return asArr(await req('GET', `/api/v1/spaces/${spaceId}/feed-items${query}`)).map(feedItem);
  },
  async markFeedItemRead(spaceId: string, itemId: string, read: boolean): Promise<void> {
    await req('POST', `/api/v1/spaces/${spaceId}/feed-items/${itemId}/read`, { read });
  },
  async markAllFeedItemsRead(spaceId: string): Promise<void> {
    await req('POST', `/api/v1/spaces/${spaceId}/feeds/read-all`);
  },
};
