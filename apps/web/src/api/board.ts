// Board spaces: threads, replies, moderation (pin/lock) and categories.

import { asArr, asObj, req } from './core';

export interface BoardPost {
  id: string;
  parent_id: string | null;
  author: string;
  title: string;
  body: string;
  cover_node_id: string | null;
  created_at: string;
  edited_at: string | null;
  pinned_at: string | null;
  category_id: string | null;
  locked_at: string | null;
  can_delete: boolean;
  can_edit: boolean;
  can_pin: boolean;
  can_lock: boolean;
  can_move: boolean;
}

// Two-level board category: parent_id null = top level. thread_count covers
// threads filed directly into it.
export interface BoardCategory {
  id: string;
  parent_id: string | null;
  name: string;
  position: number;
  thread_count: number;
}

function boardPost(value: unknown): BoardPost {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    parent_id: o.parent_id == null ? null : String(o.parent_id),
    author: String(o.author ?? ''),
    title: String(o.title ?? ''),
    body: String(o.body ?? ''),
    cover_node_id: o.cover_node_id == null || o.cover_node_id === '' ? null : String(o.cover_node_id),
    created_at: String(o.created_at ?? ''),
    edited_at: o.edited_at == null || o.edited_at === '' ? null : String(o.edited_at),
    pinned_at: o.pinned_at == null || o.pinned_at === '' ? null : String(o.pinned_at),
    category_id: o.category_id == null || o.category_id === '' ? null : String(o.category_id),
    locked_at: o.locked_at == null || o.locked_at === '' ? null : String(o.locked_at),
    can_delete: Boolean(o.can_delete),
    can_edit: Boolean(o.can_edit),
    can_pin: Boolean(o.can_pin),
    can_lock: Boolean(o.can_lock),
    can_move: Boolean(o.can_move),
  };
}

function boardCategory(value: unknown): BoardCategory {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    parent_id: o.parent_id == null ? null : String(o.parent_id),
    name: String(o.name ?? ''),
    position: Number(o.position ?? 0),
    thread_count: Number(o.thread_count ?? 0),
  };
}

export const boardApi = {
  async listPosts(spaceId: string): Promise<BoardPost[]> {
    return asArr(await req('GET', `/api/v1/spaces/${spaceId}/posts`)).map(boardPost);
  },
  async createPost(
    spaceId: string,
    body: string,
    opts: { parentId?: string; title?: string; coverNodeId?: string; categoryId?: string } = {},
  ): Promise<BoardPost> {
    return boardPost(
      await req('POST', `/api/v1/spaces/${spaceId}/posts`, {
        body,
        title: opts.title ?? '',
        ...(opts.parentId ? { parent_id: opts.parentId } : {}),
        ...(opts.coverNodeId ? { cover_node_id: opts.coverNodeId } : {}),
        ...(opts.categoryId ? { category_id: opts.categoryId } : {}),
      }),
    );
  },
  async editPost(spaceId: string, postId: string, body: string): Promise<BoardPost> {
    return boardPost(await req('PATCH', `/api/v1/spaces/${spaceId}/posts/${postId}`, { body }));
  },
  async deletePost(spaceId: string, postId: string): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${spaceId}/posts/${postId}`);
  },
  // The board owner pins threads; pinned threads float to the top.
  async pinPost(spaceId: string, postId: string, pinned: boolean): Promise<BoardPost> {
    return boardPost(await req('POST', `/api/v1/spaces/${spaceId}/posts/${postId}/pin`, { pinned }));
  },
  // Locking a thread freezes replies; the thread's author or the board's
  // owner may lock and unlock.
  async lockPost(spaceId: string, postId: string, locked: boolean): Promise<BoardPost> {
    return boardPost(await req('POST', `/api/v1/spaces/${spaceId}/posts/${postId}/lock`, { locked }));
  },
  // Move a thread between categories (owner or admin); null = General.
  async setPostCategory(spaceId: string, postId: string, categoryId: string | null):
    Promise<BoardPost> {
    return boardPost(await req('POST', `/api/v1/spaces/${spaceId}/posts/${postId}/category`,
      { category_id: categoryId }));
  },
  async listCategories(spaceId: string):
    Promise<{ categories: BoardCategory[]; canManage: boolean; generalLabel: string }> {
    const o = asObj(await req('GET', `/api/v1/spaces/${spaceId}/board-categories`));
    return {
      categories: asArr(o.categories).map(boardCategory),
      canManage: Boolean(o.can_manage),
      generalLabel: String(o.general_label ?? 'General'),
    };
  },
  async createCategory(spaceId: string, name: string, parentId?: string): Promise<BoardCategory> {
    return boardCategory(await req('POST', `/api/v1/spaces/${spaceId}/board-categories`,
      parentId ? { name, parent_id: parentId } : { name }));
  },
  async renameCategory(spaceId: string, categoryId: string, name: string): Promise<BoardCategory> {
    return boardCategory(await req('PATCH', `/api/v1/spaces/${spaceId}/board-categories/${categoryId}`,
      { name }));
  },
  // The uncategorized tab is a label, not a category row: renaming it leaves
  // the threads unfiled.
  async renameGeneral(spaceId: string, name: string): Promise<string> {
    const o = asObj(await req('PATCH', `/api/v1/spaces/${spaceId}/board-general`, { name }));
    return String(o.general_label ?? name);
  },
  async deleteCategory(spaceId: string, categoryId: string): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${spaceId}/board-categories/${categoryId}`);
  },
};
