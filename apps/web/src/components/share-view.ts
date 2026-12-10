// Public share page (#/share/:token): password unlock, browsing, downloads.
// No auth token required; unlocked passwords live in state for this tab only.

import { api, saveBlob, type NodeInfo } from '../api';
import { clear, h } from '../dom';
import { fmtBytes } from '../format';
import { icon } from '../icons';
import { toast } from './toast';

// Unlocked share passwords live in sessionStorage: per-tab, gone when closed.
function passwordFor(token: string): string | undefined {
  return sessionStorage.getItem(`ether.share.${token}`) ?? undefined;
}

// Public visitors cannot call the authenticated node API, so the directory
// chain is tracked from listings seen this session (nodeId -> parent context).
const navMemory = new Map<string, { parentId: string | null; name: string }>();

function rememberChain(parentId: string | null, children: NodeInfo[]): void {
  for (const node of children) navMemory.set(node.id, { parentId, name: node.name });
}

function chainFor(rootId: string, dirId: string): Array<{ id: string; name: string }> {
  const chain: Array<{ id: string; name: string }> = [];
  let cursor: string | null = dirId;
  let guard = 0;
  while (cursor && cursor !== rootId && guard++ < 64) {
    const known = navMemory.get(cursor);
    chain.unshift({ id: cursor, name: known?.name ?? '…' });
    cursor = known?.parentId ?? null;
  }
  return chain;
}

export async function shareView(root: HTMLElement, token: string, dirId: string | null): Promise<void> {
  clear(root);
  root.append(h('div', { class: 'auth-wrap' }, h('div', { class: 'auth-card' },
    h('div', { class: 'auth-logo' }, icon('ether'), h('span', null, 'eth', h('em', null, 'er'))),
    h('p', { class: 'auth-sub' }, 'Opening shared link…'))));

  let head: { node: NodeInfo; perms: string; locked: boolean; expires_at: string | null };
  try {
    head = await api.resolveShare(token, passwordFor(token));
  } catch (err) {
    renderError(root, err instanceof Error ? err.message : 'Link not found');
    return;
  }

  if (head.locked) {
    renderLockForm(root, token, head.node.name);
    return;
  }
  await renderBrowse(root, token, head, dirId);
}

function renderError(root: HTMLElement, message: string): void {
  clear(root);
  root.append(h('div', { class: 'auth-wrap' }, h('div', { class: 'auth-card' },
    h('div', { class: 'empty-state' }, icon('close'),
      h('strong', null, 'Link unavailable'), h('span', null, message)))));
}

function renderLockForm(root: HTMLElement, token: string, name: string): void {
  const errorBox = h('div', { class: 'form-error' });
  const password = h('input', {
    type: 'password',
    placeholder: 'Share password',
    autocomplete: 'current-password',
  }) as HTMLInputElement;
  clear(root);
  root.append(h('div', { class: 'auth-wrap' }, h('div', { class: 'auth-card lock-form' },
    h('div', { class: 'auth-logo' }, icon('lock'), h('span', null, 'eth', h('em', null, 'er'))),
    h('p', { class: 'auth-sub' }, `“${name}” is password-protected`),
    h('form', {
      onSubmit: async (event: Event) => {
        event.preventDefault();
        errorBox.textContent = '';
        try {
          await api.unlockShare(token, password.value);
          sessionStorage.setItem(`ether.share.${token}`, password.value);
          password.value = '';
          location.reload();
        } catch (err) {
          errorBox.textContent = err instanceof Error ? err.message : 'Wrong password';
        }
      },
    },
      h('div', { class: 'field' }, h('label', null, 'Password'), password),
      errorBox,
      h('button', { class: 'btn', type: 'submit' }, icon('lock'), 'Unlock')))));
  password.focus();
}

async function renderBrowse(
  root: HTMLElement,
  token: string,
  head: { node: NodeInfo; perms: string; locked: boolean; expires_at: string | null },
  dirId: string | null,
): Promise<void> {
  const crumbs = h('div', { class: 'breadcrumbs' }, h('button', {
    class: `crumb${dirId ? '' : ' here'}`,
    onClick: () => {
      location.hash = `#/share/${token}`;
    },
  }, head.node.name));

  const rootId = head.node.id;
  const currentId = dirId ?? rootId;
  const chain = dirId ? chainFor(rootId, dirId) : [];
  chain.forEach((entry, index) => {
    const last = index === chain.length - 1;
    crumbs.append(
      h('span', { class: 'crumb-sep' }, icon('chevron')),
      h('button', {
        class: `crumb${last ? ' here' : ''}`,
        onClick: () => {
          location.hash = `#/share/${token}/n/${entry.id}`;
        },
      }, entry.name),
    );
  });

  const body = h('tbody');
  const card = h('div', { class: 'card' }, h('table', { class: 'file-table' },
    h('thead', null, h('tr', null,
      h('th', null, 'Name'), h('th', null, 'Size'), h('th', null, ''))),
    body));

  clear(root);
  root.append(h('div', { class: 'share-wrap' },
    h('div', { class: 'share-hero' },
      icon(head.node.is_dir ? 'folder' : 'file'),
      h('div', null,
        h('h1', null, head.node.name),
        h('p', null,
          head.perms === 'rw' ? 'read + write' : 'read-only',
          head.expires_at ? ` · expires ${new Date(head.expires_at).toLocaleDateString()}` : '',
          passwordFor(token) ? ' · password unlocked' : ''))),
    h('div', { class: 'page-head' }, crumbs),
    card));

  const children = await api.shareChildren(token,
    currentId === rootId ? null : currentId, passwordFor(token)).catch((err: Error) => {
    toast(`Could not list folder contents: ${err.message}`, 'error');
    return [];
  });
  rememberChain(currentId === rootId ? null : currentId, children);
  if (children.length === 0) {
    body.append(h('tr', null, h('td', { colspan: '3' },
      h('div', { class: 'empty-state' }, icon('folder'), h('strong', null, 'Empty')))));
  }
  children.sort((a, b) => Number(b.is_dir) - Number(a.is_dir) || a.name.localeCompare(b.name));
  for (const node of children) {
    const row = h('tr', { class: 'row' },
      h('td', null, h('span', { class: 'node-name' },
        icon(node.is_dir ? 'folder' : 'file'), h('span', null, node.name))),
      h('td', { class: 'cell-size' }, node.is_dir ? '—' : fmtBytes(node.size)),
      h('td', { class: 'cell-actions' },
        node.is_dir ? h('span') : h('button', {
          class: 'icon-btn',
          title: 'Download',
          onClick: async () => {
            try {
              toast(`Downloading ${node.name}…`);
              saveBlob(node.name, await api.shareDownload(token, node.id, passwordFor(token)));
            } catch (err) {
              toast((err as Error).message, 'error');
            }
          },
        }, icon('download'))));
    row.addEventListener('click', () => {
      if (node.is_dir) location.hash = `#/share/${token}/n/${node.id}`;
    });
    body.append(row);
  }
}
