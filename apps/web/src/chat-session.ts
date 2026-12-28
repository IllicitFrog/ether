// Chat identity lifecycle: the one ECDH identity per user lives in memory for
// the page session only, recovered from its vault-sealed server copy. The
// vault key is dropped after the unlock so the vault's auto-lock survives. No
// key, no chat; changing the key starts a fresh era (see messages-view.ts).

import { api, VaultMeta } from './api';
import { h } from './dom';
import {
  generateIdentity, publicKeySpkiOf, sealIdentityForVault, unwrapIdentityFromVault,
} from './chat-crypto';
import type { ChatIdentity } from './chat-crypto';
import { checkKey, deriveKey } from './vault-crypto';
import type { Sealed } from './vault-crypto';
import { confirmDialog, eyeToggle } from './components/dialog';

interface ChatSession {
  identity: ChatIdentity;
}

let session: ChatSession | null = null;

// Logout and page unload both end the session; the key lives nowhere.
export function clearChatSession(): void {
  session = null;
}

export type ChatSessionResult =
  | { kind: 'ready'; identity: ChatIdentity }
  | { kind: 'none' } // the account has no chat key: offer generation
  | { kind: 'locked' }; // the unlock was dismissed or cannot succeed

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
      h('div', { class: 'field' }, h('label', null, 'Vault password'), eyeToggle(pw)),
      errorBox,
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: () => done(null) }, 'Cancel'),
        unlockBtn));
    backdrop.append(h('div', { class: 'modal' },
      h('div', { class: 'modal-head' }, h('h2', null, 'Unlock your vault')),
      h('p', { class: 'p-muted' },
        'Your vault password unwraps your chat key for this session. It is used once and ',
        'never stored — the key lives in memory until the page closes or you sign out.'),
      form));
    backdrop.addEventListener('click', (event: Event) => {
      if (event.target === backdrop) done(null);
    });
    document.body.append(backdrop);
    pw.focus();
  });
}

// Derives and verifies the vault key, re-prompting on a wrong password. The
// key is derived once — the check and the work share it (PBKDF2 at 600k
// iterations is not a cost to pay twice).
async function vaultKeyOnce(meta: VaultMeta): Promise<CryptoKey | null> {
  const check = JSON.parse(meta.check_blob) as Sealed;
  let derived: CryptoKey | null = null;
  const password = await vaultPasswordDialog(async (candidate) => {
    derived = await deriveKey(candidate, meta.salt, false, meta.iterations);
    return checkKey(derived, check);
  });
  if (password == null) return null;
  return derived ?? (await deriveKey(password, meta.salt, false, meta.iterations));
}

// Seals the fresh identity under the vault key and registers it. The vault
// key is used here and then dropped — it is not kept in the session.
async function installSession(identity: ChatIdentity, vaultKey: CryptoKey):
  Promise<ChatIdentity> {
  const sealed = await sealIdentityForVault(identity.privateKey, vaultKey);
  await api.putChatIdentity(identity.publicKeySpki, sealed.blob, sealed.iv);
  session = { identity };
  return identity;
}

// Recovers the sealed private key, verifying it pairs with the server's
// public_key row (a swap would make peers wrap for a key we cannot open).
// Returns null when unrecoverable.
async function recoverIdentity(sealed: Sealed, vaultKey: CryptoKey,
  serverSpki: string): Promise<CryptoKey | null> {
  let privateKey: CryptoKey;
  try {
    privateKey = await unwrapIdentityFromVault(sealed, vaultKey);
  } catch {
    return null;
  }
  try {
    return await publicKeySpkiOf(privateKey) === serverSpki ? privateKey : null;
  } catch {
    return null;
  }
}

// The session entry point: cached identity, or recover the vault-sealed one
// with a single password prompt.
export async function getChatSession(userId: string): Promise<ChatSessionResult> {
  if (session != null) return { kind: 'ready', identity: session.identity };
  const row = await api.getChatIdentity();
  if (row == null) return { kind: 'none' };
  const meta = await api.getVault();
  if (meta == null) return { kind: 'none' };
  const vaultKey = await vaultKeyOnce(meta);
  if (vaultKey == null) return { kind: 'locked' };
  const privateKey = await recoverIdentity({ blob: row.blob, iv: row.iv }, vaultKey,
    row.public_key);
  if (privateKey != null) {
    session = { identity: { userId, privateKey, publicKeySpki: row.public_key } };
    return { kind: 'ready', identity: session.identity };
  }
  // The seal does not match this vault (rekeyed without a re-seal, or the
  // vault was reset), or the stored public key does not pair with the
  // sealed private key. Nothing recovers it: only a replacement moves forward.
  const ok = await confirmDialog('Replace your chat key?',
    'The stored chat key cannot be unwrapped with this vault. A new key starts a fresh era: messages sent before it become sealed for everyone.',
    'Replace key');
  if (!ok) return { kind: 'locked' };
  const identity = await newChatKey(userId, vaultKey);
  return identity != null ? { kind: 'ready', identity } : { kind: 'locked' };
}

// First key for this account, sealed at birth.
export async function createChatIdentity(userId: string): Promise<ChatIdentity | null> {
  if (session != null) return session.identity;
  const meta = await api.getVault();
  if (meta == null) return null; // no vault — no chat key
  const vaultKey = await vaultKeyOnce(meta);
  if (vaultKey == null) return null;
  return installSession(await generateIdentity(userId), vaultKey);
}

// The explicit replacement: a new identity everywhere, old conversations go
// stale (the hard cut). `knownKey` skips the password prompt when the caller
// already derived the vault key.
export async function newChatKey(userId: string, knownKey?: CryptoKey):
  Promise<ChatIdentity | null> {
  const meta = await api.getVault();
  if (meta == null) return null;
  const vaultKey = knownKey ?? await vaultKeyOnce(meta);
  if (vaultKey == null) return null;
  return installSession(await generateIdentity(userId), vaultKey);
}

// Recovers the identity with an already-derived vault key — the vault rekey
// flows hold one — and installs the session without prompting.
async function unlockChatWithVaultKey(userId: string, vaultKey: CryptoKey):
  Promise<ChatIdentity | null> {
  if (session != null) return session.identity;
  const row = await api.getChatIdentity();
  if (row == null) return null;
  const privateKey = await recoverIdentity({ blob: row.blob, iv: row.iv }, vaultKey,
    row.public_key);
  if (privateKey == null) return null;
  session = { identity: { userId, privateKey, publicKeySpki: row.public_key } };
  return session.identity;
}

// Vault rekey: re-seal the chat identity under the new vault key so the next
// session can unlock. Best-effort — an identity sealed under an even older
// key stays as-is, and the next unlock offers replacement instead.
export async function resealChatIdentityForRekey(userId: string, oldKey: CryptoKey,
  newKey: CryptoKey): Promise<void> {
  const identity = session?.identity ?? await unlockChatWithVaultKey(userId, oldKey);
  if (identity == null) return;
  const sealed = await sealIdentityForVault(identity.privateKey, newKey);
  await api.putChatIdentity(identity.publicKeySpki, sealed.blob, sealed.iv);
}
