// Chat identity lifecycle, shared by the messages view and Settings. The
// one ECDH identity per user lives in IndexedDB and is always sealed under
// the vault key on the server: no vault — no chat key — no chat. A new
// device recovers the key with a single vault unlock (the password is used
// transiently and never stored); a lost or damaged key is replaced by an
// explicit "new chat key" action, which makes conversations wrapped for the
// old key unreadable until a member who still holds them re-wraps.

import { api, VaultMeta } from '../api';
import { h } from '../dom';
import {
  forgetLocalIdentity, generateIdentity, importIdentity, loadLocalIdentity,
  sealIdentityForVault, unwrapIdentityFromVault,
} from '../chat-crypto';
import type { ChatIdentity } from '../chat-crypto';
import { checkKey, deriveKey } from '../vault-crypto';
import type { Sealed } from '../vault-crypto';
import { confirmDialog } from './dialog';

// Asks for the vault password; `verify` lets the caller reject a wrong one
// in-place (the dialog stays up with the error shown).
function vaultPasswordDialog(verify?: (password: string) => Promise<boolean>): Promise<string | null> {
  return new Promise((resolve) => {
    const pw = h('input', {
      type: 'password', placeholder: 'Vault password', autofocus: 'true',
    }) as HTMLInputElement;
    const errorBox = h('div', { class: 'form-error' });
    const unlockBtn = h('button', { class: 'btn primary', type: 'submit' }, 'Unlock');
    const done = (value: string | null): void => {
      backdrop.remove();
      resolve(value);
    };
    const backdrop = h('div', { class: 'modal-backdrop' });
    const form = h('form', {
      onSubmit: (event: Event) => {
        event.preventDefault();
        if (pw.value === '') return;
        if (verify == null) {
          done(pw.value);
          return;
        }
        unlockBtn.setAttribute('disabled', 'true');
        void verify(pw.value).then((ok) => {
          if (ok) {
            done(pw.value);
          } else {
            errorBox.textContent = 'Wrong vault password.';
            unlockBtn.removeAttribute('disabled');
          }
        });
      },
    },
      h('div', { class: 'field' }, h('label', null, 'Vault password'), pw),
      errorBox,
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: () => done(null) }, 'Cancel'),
        unlockBtn));
    backdrop.append(h('div', { class: 'modal' },
      h('div', { class: 'modal-head' }, h('h2', null, 'Unlock your vault')),
      h('p', { class: 'p-muted' },
        'Your vault password unwraps your chat key for this device. It is used once and ',
        'never stored — the chat key itself is kept from then on.'),
      form));
    backdrop.addEventListener('click', (event: Event) => {
      if (event.target === backdrop) done(null);
    });
    document.body.append(backdrop);
    pw.focus();
  });
}

// Derives and verifies the vault key, re-prompting on a wrong password.
async function vaultKeyOnce(meta: VaultMeta): Promise<CryptoKey | null> {
  const check = JSON.parse(meta.check_blob) as Sealed;
  const password = await vaultPasswordDialog(async (candidate) => {
    const key = await deriveKey(candidate, meta.salt);
    return checkKey(key, check);
  });
  if (password == null) return null;
  return deriveKey(password, meta.salt);
}

// Mints a fresh identity and seals it under the vault. `knownKey` skips the
// password prompt when the caller already verified it.
async function mintIdentity(
  userId: string, meta: VaultMeta, knownKey?: CryptoKey,
): Promise<ChatIdentity | null> {
  const identity = await generateIdentity(userId);
  const vaultKey = knownKey ?? await vaultKeyOnce(meta);
  if (vaultKey == null) return null; // dismissed: no half-synced identity
  const sealed = await sealIdentityForVault(identity.privateKey, vaultKey);
  await api.putChatIdentity(identity.publicKeySpki, sealed.blob, sealed.iv);
  return identity;
}

// The explicit replacement: Settings action and the locked-out recovery
// path. Old conversations wrapped for the previous key go stale.
export async function newChatKey(userId: string): Promise<ChatIdentity | null> {
  const meta = await api.getVault();
  if (meta == null) return null;
  return mintIdentity(userId, meta);
}

// Discards the device copy and re-derives it from the vault seal — the
// recovery when a stale or damaged local key shadows a good sealed one.
export async function reloadChatIdentityFromVault(userId: string): Promise<ChatIdentity | null> {
  const row = await api.getChatIdentity();
  const meta = await api.getVault();
  if (row == null || row.blob === '' || meta == null) return null;
  const vaultKey = await vaultKeyOnce(meta);
  if (vaultKey == null) return null;
  const privateKey = await unwrapIdentityFromVault({ blob: row.blob, iv: row.iv }, vaultKey);
  await forgetLocalIdentity(userId); // drop the stale copy; import saves fresh
  return importIdentity(userId, privateKey, row.public_key);
}

export async function ensureChatIdentity(userId: string): Promise<ChatIdentity | null> {
  const local = await loadLocalIdentity(userId);
  if (local != null) return local;

  // No vault — no chat key, no chat.
  const meta = await api.getVault();
  if (meta == null) return null;

  const row = await api.getChatIdentity();
  if (row != null && row.blob !== '') {
    // Known identity: unwrap it from the vault with a one-time password.
    const vaultKey = await vaultKeyOnce(meta);
    if (vaultKey == null) return null;
    try {
      const privateKey = await unwrapIdentityFromVault(
        { blob: row.blob, iv: row.iv }, vaultKey);
      return importIdentity(userId, privateKey, row.public_key);
    } catch {
      // The seal does not match this vault (rekeyed outside the re-seal
      // flow, or the vault was reset): only a replacement moves forward.
      const ok = await confirmDialog('Replace your chat key?',
        'The stored chat key cannot be unwrapped with this vault — it was sealed under an older vault password. Creating a new key makes conversations held under the old key unreadable until a member who still holds them re-wraps.',
        'Replace key');
      if (!ok) return null;
      return await mintIdentity(userId, meta, vaultKey);
    }
  }
  if (row != null) {
    // A row with an empty blob predates vault-required keys: its device-only
    // private key is gone with the device. Nothing to recover — replace.
    const ok = await confirmDialog('Create a new chat key?',
      'No vault-sealed chat key exists for this account — a device-only key from an older version was likely lost. A new key cannot read old conversations until a member who still holds them re-wraps.',
      'Create key');
    if (!ok) return null;
  }
  // First key for this user, sealed at birth.
  return await mintIdentity(userId, meta);
}

// Settings action: seal the current local identity into the vault (covers
// the pre-simplification device-only row).
export async function syncChatIdentityToVault(identity: ChatIdentity): Promise<boolean> {
  const meta = await api.getVault();
  if (meta == null) {
    return false;
  }
  const vaultKey = await vaultKeyOnce(meta);
  if (vaultKey == null) return false;
  const sealed = await sealIdentityForVault(identity.privateKey, vaultKey);
  await api.putChatIdentity(identity.publicKeySpki, sealed.blob, sealed.iv);
  return true;
}

// Re-seal the server copy after a vault rekey (new vault key in hand).
export async function resealIdentityAfterRekey(identity: ChatIdentity, vaultKey: CryptoKey): Promise<void> {
  const sealed = await sealIdentityForVault(identity.privateKey, vaultKey);
  await api.putChatIdentity(identity.publicKeySpki, sealed.blob, sealed.iv);
}
