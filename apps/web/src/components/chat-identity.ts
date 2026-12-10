// Chat identity lifecycle, shared by the messages view and Settings. The
// one ECDH identity per user lives in IndexedDB; when a vault exists its
// private key is also sealed under the vault key on the server, so a new
// device recovers it with a single vault unlock (the password is used
// transiently and never stored).

import { api, VaultMeta } from '../api';
import { h } from '../dom';
import {
  generateIdentity, importIdentity, loadLocalIdentity, sealIdentityForVault,
  unwrapIdentityFromVault,
} from '../chat-crypto';
import type { ChatIdentity } from '../chat-crypto';
import { checkKey, deriveKey } from '../vault-crypto';
import type { Sealed } from '../vault-crypto';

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
    backdrop.addEventListener('click', (event) => {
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

export async function ensureChatIdentity(userId: string): Promise<ChatIdentity | null> {
  const local = await loadLocalIdentity(userId);
  if (local != null) return local;

  const row = await api.getChatIdentity();
  if (row != null && row.blob !== '') {
    // Known identity: unwrap it from the vault with a one-time password.
    const meta = await api.getVault();
    if (meta == null) return null; // vault gone: nothing to unwrap from
    const vaultKey = await vaultKeyOnce(meta);
    if (vaultKey == null) return null;
    const privateKey = await unwrapIdentityFromVault(
      { blob: row.blob, iv: row.iv }, vaultKey);
    return importIdentity(userId, privateKey, row.public_key);
  }

  // First identity for this user. Seal it at birth when a vault exists.
  const identity = await generateIdentity(userId);
  const meta = await api.getVault();
  if (meta == null) {
    await api.putChatIdentity(identity.publicKeySpki, '', '');
    return identity;
  }
  const vaultKey = await vaultKeyOnce(meta);
  if (vaultKey == null) return null; // dismissed: no half-synced identity
  const sealed = await sealIdentityForVault(identity.privateKey, vaultKey);
  await api.putChatIdentity(identity.publicKeySpki, sealed.blob, sealed.iv);
  return identity;
}

// Settings action: sync the local identity into the vault (covers the
// vault-less-later-created or dismissed-at-birth cases).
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
