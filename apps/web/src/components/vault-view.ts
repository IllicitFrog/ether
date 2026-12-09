// Password manager: zero-knowledge vault. Entries are encrypted in the
// browser (see vault-crypto.ts); the key lives in tab memory and is dropped
// on lock, on 5 minutes of inactivity, or when the view is left.

import { api } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { confirmDialog } from './dialog';
import { toast } from './toast';
import {
  checkKey, deriveKey, generatePassword, makeCheckBlob, open, randomSaltHex, seal,
} from '../vault-crypto';

interface VaultEntry {
  title: string;
  url: string;
  username: string;
  secret: string;
  notes: string;
}

interface DecryptedItem {
  id: string;
  entry: VaultEntry;
  updated_at: string;
}

const AUTO_LOCK_MS = 5 * 60 * 1000;

function copySecret(text: string, what: string): void {
  void navigator.clipboard.writeText(text).then(
    () => toast(`${what} copied — clipboard clears on next copy`, 'success'),
    () => toast('Could not access the clipboard', 'error'),
  );
}

function entryDialog(existing?: VaultEntry): Promise<VaultEntry | null> {
  return new Promise((resolve) => {
    const title = h('input', {
      type: 'text', placeholder: 'Example site', value: existing?.title ?? '',
    }) as HTMLInputElement;
    const url = h('input', {
      type: 'url', placeholder: 'https://example.com', value: existing?.url ?? '',
    }) as HTMLInputElement;
    const username = h('input', {
      type: 'text', placeholder: 'you@example.com', value: existing?.username ?? '',
    }) as HTMLInputElement;
    const secret = h('input', {
      type: 'password', placeholder: '••••••••••', value: existing?.secret ?? '',
    }) as HTMLInputElement;
    const notes = h('textarea', {
      rows: '2', placeholder: 'Notes (encrypted)', value: existing?.notes ?? '',
    }) as HTMLTextAreaElement;
    const errorBox = h('div', { class: 'form-error' });
    const gen = h('button', { class: 'btn ghost', type: 'button' }, 'Generate');
    gen.addEventListener('click', () => {
      secret.value = generatePassword();
      secret.type = 'text';
    });
    const reveal = h('button', { class: 'btn ghost', type: 'button' }, 'Show');
    reveal.addEventListener('click', () => {
      secret.type = secret.type === 'password' ? 'text' : 'password';
      reveal.textContent = secret.type === 'password' ? 'Show' : 'Hide';
    });
    const done = (value: VaultEntry | null) => {
      backdrop.remove();
      resolve(value);
    };
    const backdrop = h('div', { class: 'modal-backdrop' });
    const form = h('form', {
      onSubmit: (event: Event) => {
        event.preventDefault();
        if (!title.value.trim() || !secret.value) {
          errorBox.textContent = 'Title and password are required.';
          return;
        }
        done({
          title: title.value.trim(),
          url: url.value.trim(),
          username: username.value.trim(),
          secret: secret.value,
          notes: notes.value.trim(),
        });
      },
    },
      h('div', { class: 'field' }, h('label', null, 'Title'), title),
      h('div', { class: 'field' }, h('label', null, 'Website'), url),
      h('div', { class: 'field' }, h('label', null, 'Username'), username),
      h('div', { class: 'field' }, h('label', null, 'Password'), secret,
        h('div', { class: 'vault-secret-actions' }, gen, reveal)),
      h('div', { class: 'field' }, h('label', null, 'Notes'), notes),
      errorBox,
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: () => done(null) }, 'Cancel'),
        h('button', { class: 'btn primary', type: 'submit' },
          existing ? 'Save changes' : 'Add entry')));
    backdrop.append(h('div', { class: 'modal' },
      h('div', { class: 'modal-head' }, h('h2', null, existing ? 'Edit entry' : 'New entry')),
      form));
    backdrop.addEventListener('click', (event) => {
      if (event.target === backdrop) done(null);
    });
    document.body.append(backdrop);
    title.focus();
  });
}

export async function vaultView(main: HTMLElement): Promise<void> {
  const body = h('div', { class: 'vault' });
  let key: CryptoKey | null = null;
  let items: DecryptedItem[] = [];
  let autoLockTimer = 0;

  const lock = (): void => {
    key = null;
    items = [];
    render();
  };
  const armAutoLock = (): void => {
    window.clearTimeout(autoLockTimer);
    if (key == null) return;
    autoLockTimer = window.setTimeout(() => {
      if (document.body.contains(body)) {
        lock();
        toast('Vault locked after inactivity');
      }
    }, AUTO_LOCK_MS);
  };
  for (const eventName of ['pointerdown', 'keydown']) {
    body.addEventListener(eventName, armAutoLock);
  }

  const renderSetup = () => {
    const master = h('input', { type: 'password' }) as HTMLInputElement;
    const confirm = h('input', { type: 'password' }) as HTMLInputElement;
    const errorBox = h('div', { class: 'form-error' });
    const create = h('button', { class: 'btn primary', type: 'submit' }, 'Create vault');
    const form = h('form', {
      onSubmit: (event: Event) => {
        event.preventDefault();
        if (master.value.length < 8) {
          errorBox.textContent = 'Use at least 8 characters.';
          return;
        }
        if (master.value !== confirm.value) {
          errorBox.textContent = 'Passwords do not match.';
          return;
        }
        create.setAttribute('disabled', 'true');
        create.textContent = 'Deriving key…';
        void (async () => {
          try {
            const salt = randomSaltHex();
            const derived = await deriveKey(master.value, salt);
            const check = await makeCheckBlob(derived);
            // The master password is sent once so the server can enforce
            // "not the same as your login password"; it is never stored.
            await api.createVault({
              salt,
              iterations: 600000,
              check_blob: JSON.stringify(check),
              master: master.value,
            });
            toast('Vault created', 'success');
            render();
          } catch (err) {
            errorBox.textContent = (err as Error).message;
            create.removeAttribute('disabled');
            create.textContent = 'Create vault';
          }
        })();
      },
    },
      h('div', { class: 'field' }, h('label', null, 'Vault password'), master),
      h('div', { class: 'field' }, h('label', null, 'Repeat vault password'), confirm),
      h('p', { class: 'p-muted vault-hint' },
        'This password unlocks your vault and is the only way to decrypt your entries — ',
        'it cannot be your login password, and it is never sent to the server again.'),
      errorBox,
      h('div', { class: 'row-between' },
        h('span', null), create));
    body.replaceChildren(
      h('div', { class: 'vault-gate' },
        h('h1', { class: 'page-title' }, icon('key'), ' Password vault'),
        h('p', { class: 'p-muted' }, 'Create a vault to store passwords, encrypted in your browser.'),
        h('div', { class: 'card vault-card' }, form)));
  };

  const renderLocked = () => {
    const master = h('input', { type: 'password', placeholder: 'Vault password' }) as HTMLInputElement;
    const errorBox = h('div', { class: 'form-error' });
    const unlock = h('button', { class: 'btn primary', type: 'submit' }, 'Unlock');
    const form = h('form', {
      onSubmit: (event: Event) => {
        event.preventDefault();
        unlock.setAttribute('disabled', 'true');
        unlock.textContent = 'Unlocking…';
        void (async () => {
          try {
            const meta = await api.getVault();
            if (meta == null) {
              render();
              return;
            }
            const derived = await deriveKey(master.value, meta.salt);
            if (!(await checkKey(derived, JSON.parse(meta.check_blob) as { blob: string; iv: string }))) {
              errorBox.textContent = 'Wrong vault password.';
              unlock.removeAttribute('disabled');
              unlock.textContent = 'Unlock';
              return;
            }
            key = derived;
            await loadItems();
            render();
            armAutoLock();
          } catch (err) {
            errorBox.textContent = (err as Error).message;
            unlock.removeAttribute('disabled');
            unlock.textContent = 'Unlock';
          }
        })();
      },
    },
      h('div', { class: 'field' }, h('label', null, 'Vault password'), master),
      errorBox,
      h('div', { class: 'row-between' },
        h('span', null), unlock));
    body.replaceChildren(
      h('div', { class: 'vault-gate' },
        h('h1', { class: 'page-title' }, icon('key'), ' Password vault'),
        h('p', { class: 'p-muted' }, 'Locked — entries are encrypted until you unlock.'),
        h('div', { class: 'card vault-card' }, form)));
    master.focus();
  };

  const loadItems = async (): Promise<void> => {
    if (key == null) return;
    const rows = await api.listVaultItems();
    items = [];
    for (const row of rows) {
      try {
        const entry = JSON.parse(await open(key, { blob: row.blob, iv: row.iv })) as VaultEntry;
        items.push({ id: row.id, entry, updated_at: row.updated_at });
      } catch {
        // Undecryptable row (corrupt or from an old key): keep it visible.
        items.push({
          id: row.id,
          entry: { title: '⚠ Undecryptable entry', url: '', username: '', secret: '', notes: '' },
          updated_at: row.updated_at,
        });
      }
    }
  };

  const renderUnlocked = () => {
    const query = h('input', {
      type: 'search', placeholder: 'Search entries…',
    }) as HTMLInputElement;
    const search = (): void => renderList();
    query.addEventListener('input', search);
    const list = h('div', { class: 'vault-list' });

    const renderList = (): void => {
      clear(list);
      const needle = query.value.trim().toLowerCase();
      const shown = items.filter((item) =>
        needle === '' ||
        [item.entry.title, item.entry.url, item.entry.username]
          .some((field) => field.toLowerCase().includes(needle)));
      if (shown.length === 0) {
        list.append(h('div', { class: 'empty-state' }, icon('key'),
          h('strong', null, items.length === 0 ? 'No entries yet' : 'Nothing matches'),
          h('span', { class: 'drop-hint' },
            items.length === 0 ? 'Add your first password below.' : 'Try a different search.')));
      }
      for (const item of shown) {
        const secretShown = { on: false };
        const secretText = h('code', { class: 'vault-secret' }, '••••••••••');
        const reveal = h('button', { class: 'icon-btn', title: 'Show password' }, icon('lock'));
        reveal.addEventListener('click', () => {
          secretShown.on = !secretShown.on;
          secretText.textContent = secretShown.on ? item.entry.secret : '••••••••••';
          reveal.title = secretShown.on ? 'Hide password' : 'Show password';
        });
        const copy = h('button', { class: 'icon-btn', title: 'Copy password' }, icon('copy'));
        copy.addEventListener('click', () => copySecret(item.entry.secret, 'Password'));
        const copyUser = h('button', { class: 'icon-btn', title: 'Copy username' }, icon('ether'));
        copyUser.addEventListener('click', () => copySecret(item.entry.username, 'Username'));
        const edit = h('button', { class: 'icon-btn', title: 'Edit' }, icon('restore'));
        edit.addEventListener('click', async () => {
          const updated = await entryDialog(item.entry);
          if (updated == null || key == null) return;
          const sealed = await seal(key, JSON.stringify(updated));
          await api.updateVaultItem(item.id, sealed.blob, sealed.iv);
          await loadItems();
          renderList();
        });
        const del = h('button', { class: 'icon-btn danger', title: 'Delete' }, icon('trash'));
        del.addEventListener('click', async () => {
          const ok = await confirmDialog('Delete entry',
            `“${item.entry.title}” will be permanently deleted.`, 'Delete');
          if (!ok) return;
          await api.deleteVaultItem(item.id);
          await loadItems();
          renderList();
        });
        list.append(h('div', { class: 'card vault-item' },
          h('div', { class: 'vault-item-main' },
            h('div', { class: 'vault-item-head' },
              h('strong', null, item.entry.title || 'Untitled'),
              item.entry.url
                ? h('a', {
                    href: item.entry.url, target: '_blank', rel: 'noopener noreferrer',
                    class: 'vault-item-url',
                  }, item.entry.url.replace(/^https?:\/\//, '').split('/')[0])
                : null),
            h('div', { class: 'vault-item-user' },
              h('span', { class: 'p-muted' }, item.entry.username || '—'),
              secretText)),
          h('div', { class: 'vault-item-actions' }, copyUser, reveal, copy, edit, del)));
      }
    };

    const addBtn = h('button', { class: 'btn primary' }, icon('plus'), 'New entry');
    addBtn.addEventListener('click', async () => {
      const entry = await entryDialog();
      if (entry == null || key == null) return;
      const sealed = await seal(key, JSON.stringify(entry));
      await api.addVaultItem(sealed.blob, sealed.iv);
      await loadItems();
      renderList();
    });

    const lockBtn = h('button', { class: 'btn soft' }, icon('lock'), 'Lock');
    lockBtn.addEventListener('click', () => {
      lock();
      toast('Vault locked', 'success');
    });

    const changeMaster = h('button', { class: 'btn ghost' }, 'Change vault password');
    changeMaster.addEventListener('click', () => {
      void (async () => {
        const next = await confirmDialog('Change vault password',
          'All entries are re-encrypted in your browser with the new password. Continue?',
          'Continue');
        if (!next || key == null) return;
        const master = window.prompt('New vault password (8+ characters, not your login password)');
        if (master == null || master.length < 8) {
          toast('Password too short', 'error');
          return;
        }
        toast('Re-encrypting vault…');
        const salt = randomSaltHex();
        const newKey = await deriveKey(master, salt);
        const check = await makeCheckBlob(newKey);
        const resealed = [];
        for (const item of items) {
          const sealed = await seal(newKey, JSON.stringify(item.entry));
          resealed.push({ id: item.id, blob: sealed.blob, iv: sealed.iv });
        }
        await api.rekeyVault({
          salt, iterations: 600000,
          check_blob: JSON.stringify(check), master, items: resealed,
        });
        key = newKey;
        toast('Vault password changed', 'success');
      })();
    });

    body.replaceChildren(
      h('div', { class: 'vault-head' },
        h('h1', { class: 'page-title' }, icon('key'), ' Password vault'),
        h('span', { class: 'spacer' }),
        h('div', { class: 'recipe-search' }, icon('search'), query),
        lockBtn, addBtn),
      list,
      h('div', { class: 'vault-foot' },
        h('span', { class: 'p-muted' },
          `${items.length} entr${items.length === 1 ? 'y' : 'ies'} · auto-locks after 5 min idle`),
        changeMaster));
    renderList();
    armAutoLock();
  };

  const render = (): void => {
    window.clearTimeout(autoLockTimer);
    void (async () => {
      const meta = await api.getVault();
      if (meta == null) {
        renderSetup();
        return;
      }
      if (key == null) {
        renderLocked();
        return;
      }
      renderUnlocked();
    })().catch((err) => toast((err as Error).message, 'error'));
  };

  render();
  clear(main);
  main.append(body);
}
