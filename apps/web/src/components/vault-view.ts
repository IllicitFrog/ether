// Password manager: zero-knowledge vault. Entries are encrypted in the
// browser (see vault-crypto.ts); the key lives in tab memory until the vault
// is locked explicitly or after 5 minutes of inactivity anywhere in the app
// — navigating away alone does not drop it, idling does.

import { api, safeUrl, VaultMeta } from '../api';
import { resealChatIdentityForRekey } from '../chat-session';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { state } from '../state';
import { confirmDialog } from './dialog';
import { dropdown } from './dropdown';
import { toast } from './toast';
import {
  checkKey, deriveKey, generatePassword, generateRecoveryCode, makeCheckBlob, open,
  randomSaltHex, seal, unwrapVaultKey, wrapVaultKey,
} from '../vault-crypto';
import type { Sealed } from '../vault-crypto';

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
  /** Folder id, '' when unfiled. */
  folder_id: string;
}

interface DecryptedFolder {
  id: string;
  name: string;
}

const AUTO_LOCK_MS = 5 * 60 * 1000;

// One vault view lives at a time; the next mount tears the previous one's
// document-level idle listeners down so they never accumulate.
let activeVaultTeardown: (() => void) | null = null;

// Generator preferences stick across entry dialogs within the tab.
const GEN_LENGTHS = [12, 16, 20, 24, 32, 40];
const genPrefs = { length: 20, symbols: true };

function copySecret(text: string, what: string): void {
  void navigator.clipboard.writeText(text).then(
    () => toast(`${what} copied to the clipboard`, 'success'),
    () => toast('Could not access the clipboard', 'error'),
  );
}

// Single text field in a modal (folder names). Returns null on cancel.
function textPromptDialog(
  heading: string, label: string, initial = '',
): Promise<string | null> {
  return new Promise((resolve) => {
    const field = h('input', { type: 'text', value: initial }) as HTMLInputElement;
    const errorBox = h('div', { class: 'form-error' });
    const done = (value: string | null): void => {
      backdrop.remove();
      resolve(value);
    };
    const backdrop = h('div', { class: 'modal-backdrop' });
    const form = h('form', {
      onSubmit: (event: Event) => {
        event.preventDefault();
        if (field.value.trim() === '') {
          errorBox.textContent = 'Name is required.';
          return;
        }
        done(field.value.trim());
      },
    },
      h('div', { class: 'field' }, h('label', null, label), field),
      errorBox,
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: () => done(null) }, 'Cancel'),
        h('button', { class: 'btn primary', type: 'submit' }, 'Save')));
    backdrop.append(h('div', { class: 'modal' },
      h('div', { class: 'modal-head' }, h('h2', null, heading)),
      form));
    backdrop.addEventListener('click', (event) => {
      if (event.target === backdrop) done(null);
    });
    document.body.append(backdrop);
    field.focus();
    field.select();
  });
}

function entryDialog(
  existing?: VaultEntry, folderId = '', folders: DecryptedFolder[] = [],
): Promise<{ entry: VaultEntry; folderId: string } | null> {
  return new Promise((resolve) => {
    const title = h('input', {
      type: 'text', placeholder: 'Example site', value: existing?.title ?? '',
    }) as HTMLInputElement;
    const url = h('input', {
      type: 'url', placeholder: 'https://example.com', value: existing?.url ?? '',
    }) as HTMLInputElement;
    const username = h('input', {
      type: 'text', autocomplete: 'off', placeholder: 'you@example.com',
      value: existing?.username ?? '',
    }) as HTMLInputElement;
    // new-password tells the browser this is not your Ether login: without it,
    // saved site credentials get autofilled into the vault entry.
    const secret = h('input', {
      type: 'password', autocomplete: 'new-password',
      placeholder: '••••••••••', value: existing?.secret ?? '',
    }) as HTMLInputElement;
    // Reveal toggle lives inside the field; generated passwords stay masked
    // until it is used.
    const eye = h('button', {
      class: 'icon-btn vault-pw-eye', type: 'button',
      title: 'Show password', 'aria-label': 'Show password',
    }, icon('eye'));
    eye.addEventListener('click', () => {
      const showing = secret.type === 'text';
      secret.type = showing ? 'password' : 'text';
      eye.replaceChildren(icon(showing ? 'eye' : 'eyeOff'));
      eye.title = showing ? 'Show password' : 'Hide password';
      eye.setAttribute('aria-label', eye.title);
    });
    const secretWrap = h('div', { class: 'vault-pw-wrap' }, secret, eye);
    const notes = h('textarea', {
      rows: '2', placeholder: 'Notes (encrypted)', value: existing?.notes ?? '',
    }) as HTMLTextAreaElement;
    // Native select: dialogs elsewhere (share-dialog) use it too, and the
    // option list stays readable with many folders.
    const folderPick = h('select', null,
      h('option', { value: '' }, 'No folder'),
      ...folders.map((folder) => h('option', { value: folder.id }, folder.name)),
    ) as HTMLSelectElement;
    folderPick.value = folderId;
    const errorBox = h('div', { class: 'form-error' });
    const lengthPick = dropdown({
      value: String(genPrefs.length),
      items: GEN_LENGTHS.map((n) => ({ value: String(n), label: `${n} characters` })),
      onChange: (value) => {
        genPrefs.length = Number(value);
      },
      title: 'Generated password length',
    });
    const symbolsCheck = h('input', {
      type: 'checkbox', class: 'vault-gen-check',
      title: 'Include symbols (!@#$…) in generated passwords',
    }) as HTMLInputElement;
    symbolsCheck.checked = genPrefs.symbols;
    symbolsCheck.addEventListener('change', () => {
      genPrefs.symbols = symbolsCheck.checked;
    });
    const gen = h('button', { class: 'btn ghost', type: 'button' }, 'Generate');
    gen.addEventListener('click', () => {
      secret.value = generatePassword(genPrefs.length, genPrefs.symbols);
    });
    const done = (value: { entry: VaultEntry; folderId: string } | null) => {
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
          entry: {
            title: title.value.trim(),
            url: url.value.trim(),
            username: username.value.trim(),
            secret: secret.value,
            notes: notes.value.trim(),
          },
          folderId: folderPick.value,
        });
      },
    },
      h('div', { class: 'field' }, h('label', null, 'Title'), title),
      h('div', { class: 'field' }, h('label', null, 'Website'), url),
      h('div', { class: 'field' }, h('label', null, 'Username'), username),
      h('div', { class: 'field' }, h('label', null, 'Password'), secretWrap,
        h('div', { class: 'vault-secret-actions' }, lengthPick,
          h('label', { class: 'vault-gen-symbols' }, symbolsCheck, 'Symbols'), gen)),
      h('div', { class: 'field' }, h('label', null, 'Notes'), notes),
      folders.length > 0
        ? h('div', { class: 'field' }, h('label', null, 'Folder'), folderPick)
        : null,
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

// Shown exactly once whenever a recovery code is issued (create, recovery,
// password change). Deliberately has no backdrop-dismiss: the code is the only
// copy the user will ever see.
function recoveryDialog(code: string): Promise<void> {
  return new Promise((resolve) => {
    const done = (): void => {
      backdrop.remove();
      resolve();
    };
    const copy = h('button', { class: 'btn soft', type: 'button' }, icon('copy'), 'Copy');
    copy.addEventListener('click', () => {
      void navigator.clipboard.writeText(code).then(
        () => toast('Recovery code copied', 'success'),
        () => toast('Could not access the clipboard', 'error'),
      );
    });
    const backdrop = h('div', { class: 'modal-backdrop' },
      h('div', { class: 'modal' },
        h('div', { class: 'modal-head' }, h('h2', null, 'Vault recovery code')),
        h('p', { class: 'p-muted' },
          'This one-time code can unlock your vault and set a new vault password if you ever ',
          'forget yours. It is not stored anywhere and cannot be shown again — write it down ',
          'or print it now.'),
        h('div', { class: 'recovery-code' }, code),
        h('p', { class: 'p-muted vault-hint' },
          'Using it re-encrypts the vault and issues a fresh code, so this one stops working.'),
        h('div', { class: 'row-between' }, copy,
          h('button', { class: 'btn primary', type: 'button', onClick: done },
            'Done — I saved it'))));
    document.body.append(backdrop);
  });
}

// Asks for a new vault password in a proper modal (window.prompt dialogs are
// unthemeable and silently auto-dismissed in embedded browsers).
function newPasswordDialog(): Promise<string | null> {
  return new Promise((resolve) => {
    const pw = h('input', {
      type: 'password', autocomplete: 'new-password',
    }) as HTMLInputElement;
    const confirm = h('input', {
      type: 'password', autocomplete: 'new-password',
    }) as HTMLInputElement;
    const errorBox = h('div', { class: 'form-error' });
    const done = (value: string | null): void => {
      backdrop.remove();
      resolve(value);
    };
    const backdrop = h('div', { class: 'modal-backdrop' });
    const form = h('form', {
      onSubmit: (event: Event) => {
        event.preventDefault();
        if (pw.value.length < 8) {
          errorBox.textContent = 'Use at least 8 characters.';
          return;
        }
        if (pw.value !== confirm.value) {
          errorBox.textContent = 'Passwords do not match.';
          return;
        }
        done(pw.value);
      },
    },
      h('div', { class: 'field' }, h('label', null, 'New vault password'), pw),
      h('div', { class: 'field' }, h('label', null, 'Repeat new vault password'), confirm),
      h('p', { class: 'p-muted vault-hint' },
        'Cannot be your login password. All entries are re-encrypted and a fresh recovery ',
        'code is issued — have pen and paper ready.'),
      errorBox,
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: () => done(null) }, 'Cancel'),
        h('button', { class: 'btn primary', type: 'submit' }, 'Change password')));
    backdrop.append(h('div', { class: 'modal' },
      h('div', { class: 'modal-head' }, h('h2', null, 'Change vault password')),
      form));
    backdrop.addEventListener('click', (event) => {
      if (event.target === backdrop) done(null);
    });
    document.body.append(backdrop);
    pw.focus();
  });
}

// Asks for the current vault password (used to re-derive the key extractably
// when adding a recovery code to an older vault).
function vaultPasswordDialog(): Promise<string | null> {
  return new Promise((resolve) => {
    const pw = h('input', {
      type: 'password', autocomplete: 'off', placeholder: 'Vault password',
    }) as HTMLInputElement;
    const done = (value: string | null): void => {
      backdrop.remove();
      resolve(value);
    };
    const backdrop = h('div', { class: 'modal-backdrop' });
    const form = h('form', {
      onSubmit: (event: Event) => {
        event.preventDefault();
        if (pw.value === '') return;
        done(pw.value);
      },
    },
      h('div', { class: 'field' }, h('label', null, 'Vault password'), pw),
      h('p', { class: 'p-muted vault-hint' },
        'Confirm your vault password to wrap its key under a new one-time recovery code.'),
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: () => done(null) }, 'Cancel'),
        h('button', { class: 'btn primary', type: 'submit' }, 'Continue')));
    backdrop.append(h('div', { class: 'modal' },
      h('div', { class: 'modal-head' }, h('h2', null, 'Set up recovery code')),
      form));
    backdrop.addEventListener('click', (event) => {
      if (event.target === backdrop) done(null);
    });
    document.body.append(backdrop);
    pw.focus();
  });
}

export async function vaultView(main: HTMLElement): Promise<void> {
  activeVaultTeardown?.();
  activeVaultTeardown = null;
  const body = h('div', { class: 'vault' });
  let key: CryptoKey | null = null;
  let items: DecryptedItem[] = [];
  let folders: DecryptedFolder[] = [];
  // Selected folder: null = all entries, '' = unfiled, else the folder id.
  let folderSel: string | null = null;
  // Ciphertext as it came from the server: undecryptable rows must survive
  // a rekey untouched instead of being sealed over with their placeholder.
  let rawRows = new Map<string, { blob: string; iv: string }>();
  let autoLockTimer = 0;

  const lock = (): void => {
    key = null;
    items = [];
    folders = [];
    folderSel = null;
    render();
  };
  const armAutoLock = (): void => {
    window.clearTimeout(autoLockTimer);
    if (key == null) return;
    // Fires wherever the user is — the key must not outlive idleness just
    // because the vault view itself was unmounted.
    autoLockTimer = window.setTimeout(() => {
      if (key != null) {
        lock();
        toast('Vault locked after inactivity');
      }
    }, AUTO_LOCK_MS);
  };
  // Document + capture: dialogs live in the body too, but input events
  // from them must also re-arm the lock (body-level listeners miss key
  // events consumed inside form fields in some paths).
  for (const eventName of ['pointerdown', 'keydown']) {
    document.addEventListener(eventName, armAutoLock, { capture: true });
  }
  activeVaultTeardown = () => {
    window.clearTimeout(autoLockTimer);
    for (const eventName of ['pointerdown', 'keydown']) {
      document.removeEventListener(eventName, armAutoLock, { capture: true });
    }
  };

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
            // Extractable only so the recovery code can wrap the raw key.
            const derived = await deriveKey(master.value, salt, true);
            const check = await makeCheckBlob(derived);
            const code = generateRecoveryCode();
            const recoverySalt = randomSaltHex();
            const wrapped = await wrapVaultKey(derived, code, recoverySalt);
            // The password stays here: the server stores only KDF params
            // and sealed blobs, so vault secrecy never depends on it.
            await api.createVault({
              salt,
              iterations: 600000,
              check_blob: JSON.stringify(check),
              recovery_salt: recoverySalt,
              recovery_blob: JSON.stringify(wrapped),
            });
            key = derived;
            await loadItems();
            render();
            await recoveryDialog(code);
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
        'pick something you do not use elsewhere; it never leaves this device.'),
      errorBox,
      h('div', { class: 'row-between' },
        h('span', null), create));
    body.replaceChildren(
      h('div', { class: 'vault-gate' },
        h('h1', { class: 'page-title' }, icon('key'), ' Password vault'),
        h('p', { class: 'p-muted' }, 'Create a vault to store passwords, encrypted in your browser.'),
        h('div', { class: 'card vault-card' }, form)));
  };

  const renderLocked = (meta: VaultMeta) => {
    const master = h('input', {
      type: 'password', autocomplete: 'off', placeholder: 'Vault password',
    }) as HTMLInputElement;
    const errorBox = h('div', { class: 'form-error' });
    const unlock = h('button', { class: 'btn primary', type: 'submit' }, 'Unlock');
    const form = h('form', {
      onSubmit: (event: Event) => {
        event.preventDefault();
        unlock.setAttribute('disabled', 'true');
        unlock.textContent = 'Unlocking…';
        void (async () => {
          try {
            const derived = await deriveKey(master.value, meta.salt, false, meta.iterations);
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
    const useCode = h('button', {
      class: 'btn ghost vault-recovery-link', type: 'button',
    }, 'Lost the vault password? Use the recovery code');
    useCode.addEventListener('click', () => renderRecovery(meta));
    body.replaceChildren(
      h('div', { class: 'vault-gate' },
        h('h1', { class: 'page-title' }, icon('key'), ' Password vault'),
        h('p', { class: 'p-muted' }, 'Locked — entries are encrypted until you unlock.'),
        h('div', { class: 'card vault-card' }, form,
          meta.recovery_blob === '' ? null : useCode)));
    master.focus();
  };

  // Unlock with the one-time recovery code: unwrap the stored vault key, then
  // immediately set a new master password and rotate to a fresh code, so the
  // exposed one is spent.
  const renderRecovery = (meta: VaultMeta) => {
    if (meta.recovery_blob === '') {
      renderLocked(meta);
      return;
    }
    const code = h('input', {
      type: 'text', placeholder: 'XXXX-XXXX-XXXX-XXXX-XXXX',
      autocomplete: 'off', spellcheck: 'false',
    }) as HTMLInputElement;
    const master = h('input', { type: 'password' }) as HTMLInputElement;
    const confirm = h('input', { type: 'password' }) as HTMLInputElement;
    const errorBox = h('div', { class: 'form-error' });
    const reset = h('button', { class: 'btn primary', type: 'submit' }, 'Recover vault');
    const fail = (message: string): void => {
      errorBox.textContent = message;
      reset.removeAttribute('disabled');
      reset.textContent = 'Recover vault';
    };
    const form = h('form', {
      onSubmit: (event: Event) => {
        event.preventDefault();
        if (master.value.length < 8) {
          fail('Use at least 8 characters.');
          return;
        }
        if (master.value !== confirm.value) {
          fail('Passwords do not match.');
          return;
        }
        reset.setAttribute('disabled', 'true');
        reset.textContent = 'Recovering…';
        void (async () => {
          let recovered: CryptoKey;
          try {
            recovered = await unwrapVaultKey(
              JSON.parse(meta.recovery_blob) as { blob: string; iv: string },
              code.value, meta.recovery_salt);
          } catch {
            fail('Wrong recovery code.');
            return;
          }
          try {
            const rows = await api.listVaultItems();
            const loaded: DecryptedItem[] = [];
            for (const row of rows) {
              const entry =
                JSON.parse(await open(recovered, { blob: row.blob, iv: row.iv })) as VaultEntry;
              loaded.push({
                id: row.id, entry, updated_at: row.updated_at, folder_id: row.folder_id,
              });
            }
            const salt = randomSaltHex();
            const newKey = await deriveKey(master.value, salt, true);
            const check = await makeCheckBlob(newKey);
            const newCode = generateRecoveryCode();
            const recoverySalt = randomSaltHex();
            const wrapped = await wrapVaultKey(newKey, newCode, recoverySalt);
            // Folder names are sealed under the same key: re-seal them in the
            // same rekey shot or they become unreadable.
            const loadedFolders: DecryptedFolder[] = [];
            const folderSeals = [];
            for (const row of await api.listVaultFolders()) {
              const name = await open(recovered, { blob: row.name_blob, iv: row.name_iv });
              loadedFolders.push({ id: row.id, name });
              const sealed = await seal(newKey, name);
              folderSeals.push({ id: row.id, name_blob: sealed.blob, name_iv: sealed.iv });
            }
            const resealed = [];
            for (const item of loaded) {
              const sealed = await seal(newKey, JSON.stringify(item.entry));
              resealed.push({ id: item.id, blob: sealed.blob, iv: sealed.iv });
            }
            await api.rekeyVault({
              salt,
              iterations: 600000,
              check_blob: JSON.stringify(check),
              recovery_salt: recoverySalt,
              recovery_blob: JSON.stringify(wrapped),
              items: resealed,
              folders: folderSeals,
            });
            key = newKey;
            items = loaded;
            folders = loadedFolders;
            // The chat identity is sealed under the vault key: follow the
            // rekey so the next session can still unlock it. Best-effort — a
            // missing identity must not block vault recovery.
            await resealChatIdentityForRekey(state.user?.id ?? '', recovered, newKey)
              .catch(() => undefined);
            render();
            armAutoLock();
            await recoveryDialog(newCode);
          } catch (err) {
            fail((err as Error).message || 'Recovery failed.');
          }
        })();
      },
    },
      h('div', { class: 'field' }, h('label', null, 'Recovery code'), code),
      h('div', { class: 'field' }, h('label', null, 'New vault password'), master),
      h('div', { class: 'field' }, h('label', null, 'Repeat new vault password'), confirm),
      h('p', { class: 'p-muted vault-hint' },
        'The code works once: the vault is re-encrypted with the new password and a fresh ',
        'recovery code is issued.'),
      errorBox,
      h('div', { class: 'row-between' },
        h('button', {
          class: 'btn ghost', type: 'button', onClick: () => renderLocked(meta),
        }, 'Back'),
        reset));
    body.replaceChildren(
      h('div', { class: 'vault-gate' },
        h('h1', { class: 'page-title' }, icon('key'), ' Password vault'),
        h('p', { class: 'p-muted' }, 'Recover access with your one-time recovery code.'),
        h('div', { class: 'card vault-card' }, form)));
    code.focus();
  };

  const loadItems = async (): Promise<void> => {
    if (key == null) return;
    const [rows, folderRows] = await Promise.all([api.listVaultItems(), api.listVaultFolders()]);
    rawRows = new Map(rows.map(r => [r.id, { blob: r.blob, iv: r.iv }]));
    items = [];
    for (const row of rows) {
      try {
        const entry = JSON.parse(await open(key, { blob: row.blob, iv: row.iv })) as VaultEntry;
        items.push({ id: row.id, entry, updated_at: row.updated_at, folder_id: row.folder_id });
      } catch {
        // Undecryptable row (corrupt or from an old key): keep it visible.
        items.push({
          id: row.id,
          entry: { title: '⚠ Undecryptable entry', url: '', username: '', secret: '', notes: '' },
          updated_at: row.updated_at,
          folder_id: row.folder_id,
        });
      }
    }
    folders = [];
    for (const row of folderRows) {
      let name: string;
      try {
        name = await open(key, { blob: row.name_blob, iv: row.name_iv });
      } catch {
        name = '⚠ unreadable folder';
      }
      folders.push({ id: row.id, name });
    }
  };

  const renderUnlocked = (meta: VaultMeta) => {
    const query = h('input', {
      type: 'search', placeholder: 'Search entries…',
    }) as HTMLInputElement;
    const search = (): void => renderList();
    query.addEventListener('input', search);
    const list = h('div', { class: 'vault-list' });
    const rail = h('div', { class: 'vault-rail' });

    // Folder rail: All entries / each folder in position order / Unfiled.
    // Folder ops refresh the rail and list in place — no full re-render,
    // which would blank the page and drop the search box mid-typing.
    const refreshFolders = async (): Promise<void> => {
      if (key == null) return;
      folders = [];
      for (const row of await api.listVaultFolders()) {
        let name: string;
        try {
          name = await open(key, { blob: row.name_blob, iv: row.name_iv });
        } catch {
          name = '⚠ unreadable folder';
        }
        folders.push({ id: row.id, name });
      }
      // A just-deleted selection falls back to All.
      if (folderSel !== null && folderSel !== '' && !folders.some((f) => f.id === folderSel)) {
        folderSel = null;
      }
      renderRail();
      renderList();
    };

    const renderRail = (): void => {
      clear(rail);
      const countIn = (match: (item: DecryptedItem) => boolean): number =>
        items.filter(match).length;
      const pick = (sel: string | null): void => {
        folderSel = sel;
        renderRail();
        renderList();
      };
      const mkRow = (label: string, sel: string | null, count: number): HTMLElement => {
        const row = h('button', { class: `vault-rail-row${folderSel === sel ? ' on' : ''}` },
          h('span', { class: 'vault-rail-label' }, label),
          h('span', { class: 'vault-rail-count' }, String(count)));
        row.addEventListener('click', () => pick(sel));
        return row;
      };
      rail.append(mkRow('All entries', null, items.length));
      for (const folder of folders) {
        const count = countIn((item) => item.folder_id === folder.id);
        const row = h('div', { class: `vault-rail-row${folderSel === folder.id ? ' on' : ''}` });
        const label = h('button', { class: 'vault-rail-label' }, folder.name);
        label.addEventListener('click', () => pick(folder.id));
        const acts = h('span', { class: 'vault-rail-acts' });
        const ren = h('button', { class: 'icon-btn', title: 'Rename folder' }, icon('restore'));
        ren.addEventListener('click', () => {
          void (async () => {
            const name = await textPromptDialog('Rename folder', 'Folder name', folder.name);
            if (name == null || name === folder.name || key == null) return;
            const sealed = await seal(key, name);
            await api.renameVaultFolder(folder.id, sealed.blob, sealed.iv);
            toast('Folder renamed', 'success');
            await refreshFolders();
          })();
        });
        const del = h('button', { class: 'icon-btn danger', title: 'Delete folder' }, icon('trash'));
        del.addEventListener('click', () => {
          void (async () => {
            const ok = await confirmDialog('Delete folder',
              `“${folder.name}” will be removed. Its ${count} ` +
              `entr${count === 1 ? 'y' : 'ies'} ${count === 1 ? 'stays' : 'stay'} in the ` +
              'vault — unfiled.', 'Delete folder');
            if (!ok) return;
            await api.deleteVaultFolder(folder.id);
            toast('Folder deleted', 'success');
            await refreshFolders();
          })();
        });
        acts.append(ren, del);
        row.append(label, acts, h('span', { class: 'vault-rail-count' }, String(count)));
        rail.append(row);
      }
      if (folders.length > 0) {
        rail.append(mkRow('Unfiled', '', countIn((item) => item.folder_id === '')));
      }
      const addFolder = h('button', { class: 'btn ghost vault-rail-new' }, icon('plus'), 'New folder');
      addFolder.addEventListener('click', () => {
        void (async () => {
          if (key == null) return;
          const name = await textPromptDialog('New folder', 'Folder name');
          if (name == null) return;
          const sealed = await seal(key, name);
          await api.createVaultFolder(sealed.blob, sealed.iv);
          toast('Folder created', 'success');
          await refreshFolders();
        })();
      });
      rail.append(addFolder);
    };

    const renderList = (): void => {
      clear(list);
      const needle = query.value.trim().toLowerCase();
      const shown = items.filter((item) => {
        if (folderSel !== null && item.folder_id !== folderSel) return false;
        return needle === '' ||
          [item.entry.title, item.entry.url, item.entry.username]
            .some((field) => field.toLowerCase().includes(needle));
      });
      if (shown.length === 0) {
        list.append(h('div', { class: 'empty-state' }, icon('key'),
          h('strong', null, items.length === 0 ? 'No entries yet' : 'Nothing matches'),
          h('span', { class: 'drop-hint' },
            items.length === 0 ? 'Add your first password below.' : 'Try a different search.')));
      }
      const folderName = (id: string): string =>
        folders.find((folder) => folder.id === id)?.name ?? '';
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
          const result = await entryDialog(item.entry, item.folder_id, folders);
          if (result == null || key == null) return;
          const sealed = await seal(key, JSON.stringify(result.entry));
          await api.updateVaultItem(item.id, sealed.blob, sealed.iv, result.folderId);
          await loadItems();
          renderRail();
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
                    href: safeUrl(item.entry.url), target: '_blank', rel: 'noopener noreferrer',
                    class: 'vault-item-url',
                  }, item.entry.url.replace(/^https?:\/\//, '').split('/')[0])
                : null,
              // Folder tag only in the All view — inside a folder it is noise.
              folderSel === null && item.folder_id !== ''
                ? h('span', { class: 'vault-item-folder' }, folderName(item.folder_id))
                : null),
            h('div', { class: 'vault-item-user' },
              h('span', { class: 'p-muted' }, item.entry.username || '—'),
              secretText)),
          h('div', { class: 'vault-item-actions' }, copyUser, reveal, copy, edit, del)));
      }
    };

    const addBtn = h('button', { class: 'btn primary' }, icon('plus'), 'New entry');
    addBtn.addEventListener('click', async () => {
      // Creating while a folder is selected files the entry there.
      const result = await entryDialog(undefined, folderSel ?? '', folders);
      if (result == null || key == null) return;
      const sealed = await seal(key, JSON.stringify(result.entry));
      await api.addVaultItem(sealed.blob, sealed.iv, result.folderId);
      await loadItems();
      renderRail();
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
        if (key == null) return;
        const oldVaultKey = key;
        const master = await newPasswordDialog();
        if (master == null) return;
        toast('Re-encrypting vault…');
        const salt = randomSaltHex();
        const newKey = await deriveKey(master, salt, true);
        const check = await makeCheckBlob(newKey);
        const code = generateRecoveryCode();
        const recoverySalt = randomSaltHex();
        const wrapped = await wrapVaultKey(newKey, code, recoverySalt);
        // Rows that never decrypted keep their original ciphertext: sealing
        // the placeholder over them would destroy the (possibly recoverable)
        // data forever.
        const resealed = [];
        for (const item of items) {
          const raw = rawRows.get(item.id);
          if (raw == null) continue;
          if (item.entry.title.startsWith('⚠ Undecryptable')) {
            resealed.push({ id: item.id, blob: raw.blob, iv: raw.iv });
            continue;
          }
          const sealed = await seal(newKey, JSON.stringify(item.entry));
          resealed.push({ id: item.id, blob: sealed.blob, iv: sealed.iv });
        }
        // Folder names live under the same key. Undecryptable names keep
        // their old ciphertext (already unreadable; re-sealing a placeholder
        // would only destroy whatever might still be recovered).
        const folderSeals = [];
        for (const folder of folders) {
          if (folder.name.startsWith('⚠ unreadable')) continue;
          const sealedName = await seal(newKey, folder.name);
          folderSeals.push({ id: folder.id, name_blob: sealedName.blob, name_iv: sealedName.iv });
        }
        await api.rekeyVault({
          salt, iterations: 600000,
          check_blob: JSON.stringify(check), items: resealed, folders: folderSeals,
          recovery_salt: recoverySalt, recovery_blob: JSON.stringify(wrapped),
        });
        key = newKey;
        // The chat identity is sealed under the vault key: follow the rekey
        // so the next session can still unlock it. Best-effort — a missing
        // identity must not block the password change.
        await resealChatIdentityForRekey(state.user?.id ?? '', oldVaultKey, newKey)
          .catch(() => undefined);
        toast('Vault password changed', 'success');
        await recoveryDialog(code);
      })();
    });

    // Vaults created before recovery codes existed have no wrap stored; this
    // adds one without changing the key (same salt/check, no item re-seals).
    const setUpRecovery = meta.recovery_blob === ''
      ? h('button', { class: 'btn ghost' }, 'Set up recovery code')
      : null;
    setUpRecovery?.addEventListener('click', () => {
      void (async () => {
        if (key == null) return;
        const password = await vaultPasswordDialog();
        if (password == null) return;
        try {
          // The unlock copy of the key is non-exportable; re-derive it
          // extractably and verify before wrapping it.
          const derived = await deriveKey(password, meta.salt, true, meta.iterations);
          if (!(await checkKey(derived, JSON.parse(meta.check_blob) as Sealed))) {
            toast('Wrong vault password', 'error');
            return;
          }
          const code = generateRecoveryCode();
          const recoverySalt = randomSaltHex();
          const wrapped = await wrapVaultKey(derived, code, recoverySalt);
          await api.rekeyVault({
            salt: meta.salt,
            iterations: meta.iterations,
            check_blob: meta.check_blob,
            recovery_salt: recoverySalt,
            recovery_blob: JSON.stringify(wrapped),
            items: [],
          });
          toast('Recovery code set up', 'success');
          await recoveryDialog(code);
          render();
        } catch (err) {
          toast((err as Error).message || 'Could not set up the recovery code', 'error');
        }
      })();
    });

    body.replaceChildren(
      h('div', { class: 'vault-head' },
        h('h1', { class: 'page-title' }, icon('key'), ' Password vault'),
        h('span', { class: 'spacer' }),
        h('div', { class: 'recipe-search' }, icon('search'), query),
        lockBtn, addBtn),
      h('div', { class: 'vault-body' },
        rail,
        h('div', { class: 'vault-main' },
          list,
          h('div', { class: 'vault-foot' },
            h('span', { class: 'p-muted' },
              `${items.length} entr${items.length === 1 ? 'y' : 'ies'} · auto-locks after 5 min idle`),
            setUpRecovery, changeMaster))));
    renderRail();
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
        renderLocked(meta);
        return;
      }
      renderUnlocked(meta);
    })().catch((err) => toast((err as Error).message, 'error'));
  };

  render();
  clear(main);
  main.append(body);
}
