// Per-user settings: account (password change), space lifecycle (soft
// delete with a recoverable grace window, restore) and the block list —
// handles may name a local user or a federated friend.

import { api, type BlockEntry, type SharedEntry, type SpaceInfo } from '../api';
import { fingerprint } from '../chat-crypto';
import { createChatIdentity, newChatKey } from '../chat-session';
import { clear, h } from '../dom';
import { icon, spaceKindIcon } from '../icons';
import { emit } from '../state';
import { confirmDialog, promptDialog } from './dialog';
import { toast } from './toast';

// Bell toggle for a space's notifications. Spaces are silent by default; the
// bell lights up when the user turned them on for that one space. The flip
// returns the new state and the button updates itself in place — a full
// settings re-render here would shift the whole page on every click.
function bellToggle(on: boolean, flip: () => Promise<boolean>): HTMLElement {
  const btn = h('button', {
    class: `icon-btn notify-btn${on ? ' on' : ''}`,
    type: 'button',
    title: on ? 'Notifications on — click to mute' : 'Notifications off — click to enable',
    'aria-label': 'Toggle notifications',
  }, icon('bell'));
  const sync = (now: boolean): void => {
    btn.classList.toggle('on', now);
    const label = now ? 'Notifications on — click to mute' : 'Notifications off — click to enable';
    btn.title = label;
    btn.setAttribute('aria-label', label);
  };
  btn.addEventListener('click', () => void (async () => {
    try {
      sync(await flip());
    } catch (err) {
      toast((err as Error).message, 'error');
    }
  })());
  return btn;
}

export async function settingsView(main: HTMLElement, me: { id: string; username: string; email: string; role: string }): Promise<void> {
  const body = h('div', { class: 'settings' });

  const renderPassword = () => {
    const current = h('input', {
      class: 'input', type: 'password', placeholder: 'Current password',
    }) as HTMLInputElement;
    const next = h('input', {
      class: 'input', type: 'password', placeholder: 'New password (8+ characters)',
    }) as HTMLInputElement;
    const confirm = h('input', {
      class: 'input', type: 'password', placeholder: 'Repeat new password',
    }) as HTMLInputElement;
    const form = h('form', { class: 'p-form settings-form' },
      h('div', { class: 'p-field' }, h('span', { class: 'p-label' }, 'Current password'), current),
      h('div', { class: 'p-field' }, h('span', { class: 'p-label' }, 'New password'), next),
      h('div', { class: 'p-field' }, h('span', { class: 'p-label' }, 'Repeat new password'), confirm),
      h('div', { class: 'p-form-actions' },
        h('button', { class: 'btn primary', type: 'submit' }, 'Change password'),
      ),
    ) as HTMLFormElement;
    form.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      if (next.value !== confirm.value) {
        toast('New passwords do not match', 'error');
        return;
      }
      try {
        await api.changePassword(current.value, next.value);
        toast('Password changed; other sessions were signed out', 'success');
        form.reset();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    return h('div', { class: 'card settings-card' },
      h('div', { class: 'admin-table-head' }, h('h2', null, 'Account'),
        h('span', { class: 'drop-hint' }, `${me.username}${me.email ? ` · ${me.email}` : ''} · ${me.role}`)),
      h('div', { class: 'settings-card-body' },
        h('p', { class: 'p-muted' },
          'Changing your password signs out every other session.'),
        form));
  };

  const renderSpaces = (spaces: SpaceInfo[]) => {
    const card = h('div', { class: 'card settings-card' },
      h('div', { class: 'admin-table-head' }, h('h2', null, 'Your spaces'),
        h('span', { class: 'drop-hint' }, 'Deleting keeps a space recoverable for the grace period')));
    const bodyBox = h('div', { class: 'settings-card-body' });
    if (spaces.length === 0) {
      bodyBox.append(h('p', { class: 'p-muted' }, 'No spaces yet.'));
    }
    // Reordering swaps two positions and PUTs the full order; the sidebar
    // follows via spaces-changed.
    const move = async (index: number, delta: -1 | 1): Promise<void> => {
      const target = index + delta;
      if (target < 0 || target >= spaces.length) return;
      const ids = spaces.map((sp) => sp.id);
      [ids[index], ids[target]] = [ids[target], ids[index]];
      try {
        await api.reorderSpaces(ids);
        emit('spaces-changed');
        await render();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    };
    spaces.forEach((s, index) => {
      const up = h('button', {
        class: 'icon-btn',
        title: 'Move up',
        disabled: index === 0 ? 'disabled' : undefined,
        onClick: () => void move(index, -1),
      }, icon('chevronUp'));
      const down = h('button', {
        class: 'icon-btn',
        title: 'Move down',
        disabled: index === spaces.length - 1 ? 'disabled' : undefined,
        onClick: () => void move(index, 1),
      }, icon('chevronDown'));
      const rename = h('button', { class: 'btn soft' }, icon('pencil'), 'Rename');
      rename.addEventListener('click', async () => {
        const name = await promptDialog('Rename space', 'Space name', s.name);
        if (name == null || name === s.name) return;
        try {
          await api.renameSpace(s.id, name);
          toast(`Space “${name}” renamed`, 'success');
          emit('spaces-changed');
          await render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      const del = h('button', { class: 'btn soft danger-hover' }, icon('trash'), 'Delete');
      del.addEventListener('click', async () => {
        const ok = await confirmDialog('Delete space',
          `“${s.name}” moves to the trash and can be restored during the grace period.`,
          'Delete');
        if (!ok) return;
        try {
          await api.deleteSpace(s.id);
          toast(`Space “${s.name}” deleted (recoverable)`, 'success');
          emit('spaces-changed');
          await render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      const row = h('div', { class: 'settings-row' },
        h('span', { class: 'settings-row-name' }, icon(spaceKindIcon(s.kind)), h('span', null, s.name),
          h('code', { class: 'p-muted' }, s.kind)),
        h('div', { class: 'settings-row-actions' }, up, down,
          bellToggle(s.notify, async () => {
            await api.setNotifPrefs({ spaceId: s.id, enabled: !s.notify });
            s.notify = !s.notify;
            return s.notify;
          }),
          rename, del));
      bodyBox.append(row);
    });
    card.append(bodyBox);
    return card;
  };

  // Spaces others share with you: mute/unmute each and leave (revoke the
  // grant) — the same removal the sidebar's Shared with me ✕ performs.
  const renderShared = (shared: SharedEntry[]) => {
    const card = h('div', { class: 'card settings-card' },
      h('div', { class: 'admin-table-head' }, h('h2', null, 'Shared spaces'),
        h('span', { class: 'drop-hint' }, 'Removing revokes your access')));
    const bodyBox = h('div', { class: 'settings-card-body' });
    if (shared.length === 0) {
      bodyBox.append(h('p', { class: 'p-muted' }, 'Nothing is shared with you yet.'));
    }
    for (const entry of shared) {
      const label = entry.group_name
        ? `via ${entry.group_name}`
        : `by ${entry.owner_username}`;
      const remove = h('button', { class: 'btn soft danger-hover' }, icon('close'), 'Remove');
      remove.addEventListener('click', async () => {
        const ok = await confirmDialog('Remove shared space',
          `You will lose access to “${entry.space_name}” unless ${entry.owner_username} ` +
          'shares it again.',
          'Remove');
        if (!ok) return;
        try {
          await api.revokeGrant(entry.grant_id);
          toast(`Removed “${entry.space_name}”`, 'success');
          emit('spaces-changed');
          await render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      const row = h('div', { class: 'settings-row' },
        h('span', { class: 'settings-row-name' },
          icon(spaceKindIcon(entry.space_kind)),
          h('span', null, entry.space_name),
          h('span', { class: 'p-muted' }, label)),
        h('div', { class: 'settings-row-actions' },
          bellToggle(entry.notify, async () => {
            await api.setNotifPrefs({ spaceId: entry.space_id, enabled: !entry.notify });
            entry.notify = !entry.notify;
            return entry.notify;
          }),
          remove));
      bodyBox.append(row);
    }
    card.append(bodyBox);
    return card;
  };

  const renderDeleted = (rows: { id: string; name: string; kind: string; days_left: number }[]) => {
    const card = h('div', { class: 'card settings-card' },
      h('div', { class: 'admin-table-head' }, h('h2', null, 'Recently deleted')));
    const bodyBox = h('div', { class: 'settings-card-body' });
    const paint = (current: typeof rows) => {
      clear(bodyBox);
      if (current.length === 0) {
        bodyBox.append(h('p', { class: 'p-muted' }, 'Nothing deleted within the grace period.'));
      }
      for (const r of current) {
        const restore = h('button', { class: 'btn soft' }, icon('restore'), 'Restore');
        restore.addEventListener('click', async () => {
          try {
            await api.restoreSpace(r.id);
            toast(`Space “${r.name}” restored`, 'success');
            emit('spaces-changed');
            await refreshDeleted();
          } catch (err) {
            toast((err as Error).message, 'error');
          }
        });
        const purge = h('button', { class: 'btn danger' }, icon('trash'), 'Force delete');
        purge.addEventListener('click', async () => {
          const ok = await confirmDialog('Force delete',
            `Delete “${r.name}” right now? The grace period is skipped and this cannot be undone.`,
            'Force delete');
          if (!ok) return;
          // The purge runs storage.gc() inline, so on a large store the 204
          // takes many seconds — show it working instead of a dead button.
          purge.disabled = true;
          purge.replaceChildren(icon('trash'), 'Deleting…');
          try {
            await api.deleteSpace(r.id, true);
            toast(`Space “${r.name}” permanently deleted`, 'success');
            // Scoped: a force-deleted space is already invisible everywhere,
            // so only this card changes — no full-page re-render.
            await refreshDeleted();
          } catch (err) {
            toast((err as Error).message, 'error');
            purge.disabled = false;
            purge.replaceChildren(icon('trash'), 'Force delete');
          }
        });
        const row = h('div', { class: 'settings-row settings-row-deleted' },
          h('span', { class: 'settings-row-name' }, icon('restore'), h('span', null, r.name),
            h('span', { class: 'p-badge' }, `${r.days_left} day${r.days_left === 1 ? '' : 's'} left`)),
          h('div', { class: 'settings-row-actions' }, restore, purge));
        bodyBox.append(row);
      }
    };
    paint(rows);
    // Scoped refresh: refetch and repaint only this card.
    async function refreshDeleted() {
      paint(await api.deletedSpaces());
    }
    card.append(bodyBox);
    return card;
  };

  const renderChatIdentity = () => {
    const card = h('div', { class: 'card settings-card' },
      h('div', { class: 'admin-table-head' }, h('h2', null, 'Chat identity'),
        h('span', { class: 'drop-hint' }, 'Key for end-to-end encrypted messages')));
    const bodyBox = h('div', { class: 'settings-card-body' });
    // The chat notifications toggle lives above the key state and survives
    // the key section's re-renders; chat notifications default on.
    const notifyRow = h('div', { class: 'settings-row' });
    const keyBox = h('div');
    bodyBox.append(notifyRow, keyBox);
    card.append(bodyBox);
    void (async () => {
      // Render the toggle with defaults even if the fetch fails — a hidden
      // row reads as "no such setting"; the flip itself surfaces errors.
      let prefs = { chat: true, spaces: [] as string[] };
      try {
        prefs = await api.notifPrefs();
      } catch {
        toast('Could not load notification preferences', 'error');
      }
      const state_label = h('span', { class: 'p-muted' }, prefs.chat ? 'on' : 'muted');
      notifyRow.replaceChildren(
        h('span', { class: 'settings-row-name' }, icon('bell'),
          h('span', null, 'Message notifications'), state_label),
        h('span', { class: 'admin-actions' },
          bellToggle(prefs.chat, async () => {
            await api.setNotifPrefs({ chat: !prefs.chat });
            prefs.chat = !prefs.chat;
            state_label.textContent = prefs.chat ? 'on' : 'muted';
            return prefs.chat;
          })));
    })();
    void (async () => {
      const [row, vault] = await Promise.all([api.getChatIdentity(), api.getVault()]);
      if (vault == null) {
        // No vault: no chat key, no chat — that is the whole model.
        keyBox.replaceChildren(h('div', { class: 'settings-row' },
          h('span', { class: 'settings-row-name' },
            h('span', null, 'Chat needs a vault'),
            h('span', { class: 'p-muted' },
              'Create a password vault to get a chat encryption key')),
          h('span', { class: 'admin-actions' })));
        return;
      }
      if (row == null) {
        const create = h('button', { class: 'btn primary' }, 'Create chat key');
        create.addEventListener('click', async () => {
          try {
            const identity = await createChatIdentity(me.id);
            if (identity == null) return;
            toast('Chat key created', 'success');
            await render();
          } catch (err) {
            toast((err as Error).message, 'error');
          }
        });
        keyBox.replaceChildren(h('div', { class: 'settings-row' },
          h('span', { class: 'settings-row-name' },
            h('span', null, 'No chat key yet'),
            h('span', { class: 'p-muted' }, 'Needed to read and send encrypted messages')),
          h('span', { class: 'admin-actions' }, create)));
        return;
      }
      // Key exists: the session loads it from the vault seal on demand, so
      // the only action left is the explicit replacement — a new identity
      // that hard-cuts every conversation at the change point.
      const replace = h('button', {
        class: 'btn soft danger-hover',
        onClick: async () => {
          const ok = await confirmDialog('New chat key?',
            'A new key starts a fresh era in every conversation you are in: messages sent before it become sealed for everyone, including you. Continue?',
            'New chat key');
          if (!ok) return;
          try {
            const identity = await newChatKey(me.id);
            if (identity == null) return;
            toast('New chat key created', 'success');
            await render();
          } catch (err) {
            toast((err as Error).message, 'error');
          }
        },
      }, icon('key'), 'New chat key');
      const fp = await fingerprint(row.public_key);
      keyBox.replaceChildren(h('div', { class: 'settings-row' },
        h('span', { class: 'settings-row-name' }, icon('key'),
          h('code', { class: 'p-muted' }, fp),
          h('span', { class: 'p-muted' }, 'Sealed in your vault')),
        h('span', { class: 'admin-actions' }, replace)));
    })().catch(() => {
      keyBox.replaceChildren(
        h('p', { class: 'p-muted' }, 'Could not load the chat identity.'));
    });
    return card;
  };

  // Download a single-file zip of this account (originals + sealed vault and
  // chat blobs); restoring recreates "Restored ..." spaces, never merges.
  const renderBackup = () => {
    const status = h('span', { class: 'p-muted' }, '');
    const download = h('button', {
      class: 'btn primary', type: 'button',
      onClick: async () => {
        status.textContent = 'Building backup…';
        try {
          const blob = await api.downloadBackup();
          const url = URL.createObjectURL(blob);
          const date = new Date().toISOString().slice(0, 10).replace(/-/g, '');
          const link = h('a', { href: url, download: `ether-backup-${date}.zip` });
          link.click();
          URL.revokeObjectURL(url);
          status.textContent = `Backup downloaded (${blob.size} bytes).`;
        } catch (err) {
          status.textContent = '';
          toast((err as Error).message, 'error');
        }
      },
    }, 'Download backup');
    const file = h('input', {
      type: 'file', accept: '.zip,application/zip', class: 'hidden',
    }) as HTMLInputElement;
    let picked: File | null = null;
    const chosen = h('span', { class: 'p-muted' }, 'No backup chosen');
    const browse = h('button', {
      class: 'btn', type: 'button',
      onClick: () => file.click(),
    }, 'Choose backup…');
    file.addEventListener('change', () => {
      picked = file.files?.[0] ?? null;
      chosen.textContent = picked ? `${picked.name} (${picked.size} bytes)` : 'No backup chosen';
    });
    const restore = h('button', {
      class: 'btn primary', type: 'button',
      onClick: async () => {
        if (!picked) {
          toast('Choose a backup .zip first', 'error');
          return;
        }
        restore.disabled = true;
        browse.disabled = true;
        try {
          const summary = await api.restoreBackup(picked, (sent, total) => {
            status.textContent = `Uploading backup… ${Math.round((sent / total) * 100)}%`;
          });
          const names = summary.created.map((sp) => sp.name).join(', ');
          status.textContent = `Restored: ${names || 'nothing'}.`;
          if (summary.notes.length > 0) toast(summary.notes[0], 'info');
          emit('spaces-changed');
        } catch (err) {
          status.textContent = '';
          toast((err as Error).message, 'error');
        } finally {
          restore.disabled = false;
          browse.disabled = false;
        }
      },
    }, 'Restore');
    const actions = h('div', { class: 'settings-row-actions' },
      download, browse, file, restore);
    const chosenRow = h('div', null, chosen);
    return h('div', { class: 'card settings-card' },
      h('div', { class: 'admin-table-head' }, h('h2', null, 'Backup'),
        h('span', { class: 'drop-hint' }, 'single file · any Ether server')),
      h('div', { class: 'settings-card-body' },
        h('p', { class: 'p-muted' },
          'A zip of everything this account owns: files in their folder trees, board, ',
          'calendar and recipes as documents, and vault and chat only as sealed blobs.',
          ' Restoring always creates new spaces; live data is never touched.'),
        actions,
        chosenRow,
        status));
  };

  // Blocking severs everything at once: spaces they own drop your access,
  // chats refuse delivery, in-flight friend requests die. Handles accept a
  // local username or a federated user@domain.
  const renderBlocks = (blocks: BlockEntry[]): HTMLElement => {
    const card = h('div', { class: 'card settings-card' },
      h('div', { class: 'admin-table-head' }, h('h2', null, 'Blocked users'),
        h('span', { class: 'drop-hint' },
          'Blocking removes you from their spaces and stops new shares')));
    const bodyBox = h('div', { class: 'settings-card-body' });
    const who = h('input', {
      class: 'text-input', type: 'text', placeholder: 'name or user@domain',
      list: 'block-handles',
    }) as HTMLInputElement;
    const datalist = h('datalist', { id: 'block-handles' });
    const blockBtn = h('button', { class: 'btn primary' }, 'Block');
    blockBtn.addEventListener('click', async () => {
      const target = who.value.trim();
      if (!target) return;
      try {
        await api.blockUser(target);
        toast(`Blocked ${target}`, 'success');
        emit('spaces-changed');
        await render();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    // Suggestions: local users plus my remote friends — a remote server's
    // directory is never offered.
    void (async () => {
      try {
        for (const person of await api.chatPeople()) {
          datalist.append(h('option', { value: person.handle }));
        }
      } catch {
        /* the input works without suggestions */
      }
    })();
    bodyBox.append(h('div', { class: 'settings-row' },
      h('span', { class: 'settings-row-name' },
        h('span', null, 'Block someone'),
        h('span', { class: 'p-muted' }, 'They cannot share with you or message you')),
      h('span', { class: 'admin-actions' }, who, blockBtn)),
      datalist);
    if (blocks.length === 0) {
      bodyBox.append(h('p', { class: 'p-muted' }, 'You have not blocked anyone.'));
    }
    for (const block of blocks) {
      const row = h('div', { class: 'settings-row' },
        h('span', { class: 'settings-row-name' }, icon('close'),
          h('span', null, block.handle)),
        h('button', { class: 'btn soft' }, 'Unblock'));
      row.querySelector('button')!.addEventListener('click', async () => {
        try {
          await api.unblockUser(block.user_id);
          toast(`Unblocked ${block.handle}`, 'success');
          await render();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      bodyBox.append(row);
    }
    card.append(bodyBox);
    return card;
  };

  async function render(): Promise<void> {
    const [spaces, deleted, shared, blocks] = await Promise.all([
      api.listSpaces(), api.deletedSpaces(), api.sharedWithMe(), api.listBlocks(),
    ]);
    body.replaceChildren(
      h('h1', { class: 'page-title' }, 'Settings'),
      renderPassword(),
      renderBackup(),
      renderChatIdentity(),
      renderSpaces(spaces),
      renderShared(shared),
      renderDeleted(deleted),
      renderBlocks(blocks),
    );
  }

  await render();
  clear(main);
  main.append(body);
}
