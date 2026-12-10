// Chat E2EE: one ECDH P-256 identity per user, synced through the vault.
// The private key lives in IndexedDB (per user) and, sealed under the vault
// key, on the server — so a new device recovers it with a one-time vault
// unlock. Conversation keys are AES-GCM, wrapped per member via ECDH; the
// server only ever sees opaque blobs.

import { fromBase64, openBytes, sealBytes, toBase64 } from './vault-crypto';
import type { Sealed } from './vault-crypto';

export interface ChatIdentity {
  userId: string;
  privateKey: CryptoKey; // ECDH P-256, extractable only for vault sync
  publicKeySpki: string; // base64
}

interface StoredIdentity {
  userId: string;
  privateKey: CryptoKey;
  publicKeySpki: string;
}

const DB_NAME = 'ether-chat';
const STORE = 'identities';

function openDb(): Promise<IDBDatabase> {
  return new Promise((resolve, reject) => {
    const request = indexedDB.open(DB_NAME, 1);
    request.onupgradeneeded = () => {
      request.result.createObjectStore(STORE);
    };
    request.onsuccess = () => resolve(request.result);
    request.onerror = () => reject(request.error ?? new Error('indexedDB open failed'));
  });
}

async function idbGet<T>(key: string): Promise<T | undefined> {
  const db = await openDb();
  return new Promise((resolve, reject) => {
    const tx = db.transaction(STORE, 'readonly');
    const request = tx.objectStore(STORE).get(key);
    request.onsuccess = () => resolve(request.result as T | undefined);
    request.onerror = () => reject(request.error ?? new Error('indexedDB get failed'));
    tx.oncomplete = () => db.close();
  });
}

async function idbPut(key: string, value: unknown): Promise<void> {
  const db = await openDb();
  return new Promise((resolve, reject) => {
    const tx = db.transaction(STORE, 'readwrite');
    tx.objectStore(STORE).put(value, key);
    tx.oncomplete = () => {
      db.close();
      resolve();
    };
    tx.onerror = () => reject(tx.error ?? new Error('indexedDB put failed'));
  });
}

export async function loadLocalIdentity(userId: string): Promise<ChatIdentity | null> {
  const stored = await idbGet<StoredIdentity>(userId);
  if (stored == null || stored.publicKeySpki == null) return null;
  // A dev-phase or restore-damaged entry can hold a CryptoKey-shaped object
  // with no underlying key: every operation on it throws. Probe with a
  // derivation against the stored public key — extractability not required
  // (older identities were minted non-extractable and still work).
  try {
    const pub = await crypto.subtle.importKey('spki', fromBase64(stored.publicKeySpki),
      { name: 'ECDH', namedCurve: 'P-256' }, false, []);
    await crypto.subtle.deriveBits({ name: 'ECDH', public: pub }, stored.privateKey, 256);
  } catch {
    await forgetLocalIdentity(userId);
    return null;
  }
  return { userId, privateKey: stored.privateKey, publicKeySpki: stored.publicKeySpki };
}

// Drops the device copy so the next ensureChatIdentity falls through to the
// vault-sealed one (recovery when the local key is stale or damaged).
export async function forgetLocalIdentity(userId: string): Promise<void> {
  const db = await openDb();
  await new Promise<void>((resolve, reject) => {
    const tx = db.transaction(STORE, 'readwrite');
    tx.objectStore(STORE).delete(userId);
    tx.oncomplete = () => {
      db.close();
      resolve();
    };
    tx.onerror = () => reject(tx.error ?? new Error('indexedDB delete failed'));
  });
}

async function saveLocalIdentity(identity: ChatIdentity): Promise<void> {
  await idbPut(identity.userId, {
    userId: identity.userId,
    privateKey: identity.privateKey,
    publicKeySpki: identity.publicKeySpki,
  } satisfies StoredIdentity);
}

export async function generateIdentity(userId: string): Promise<ChatIdentity> {
  const pair = await crypto.subtle.generateKey({ name: 'ECDH', namedCurve: 'P-256' },
    true, ['deriveKey', 'deriveBits']);
  const spki = new Uint8Array(await crypto.subtle.exportKey('spki', pair.publicKey));
  const identity = { userId, privateKey: pair.privateKey, publicKeySpki: toBase64(spki) };
  await saveLocalIdentity(identity);
  return identity;
}

export async function importIdentity(
  userId: string, privateKey: CryptoKey, publicKeySpki: string,
): Promise<ChatIdentity> {
  const identity = { userId, privateKey, publicKeySpki };
  await saveLocalIdentity(identity);
  return identity;
}

// ---- vault sync -----------------------------------------------------------------

// The identity's private key sealed under the vault key; stored server-side
// so any device that can unlock the vault recovers the chat identity.
export async function sealIdentityForVault(
  privateKey: CryptoKey, vaultKey: CryptoKey,
): Promise<Sealed> {
  const pkcs8 = new Uint8Array(await crypto.subtle.exportKey('pkcs8', privateKey));
  return sealBytes(vaultKey, pkcs8);
}

export async function unwrapIdentityFromVault(
  sealed: Sealed, vaultKey: CryptoKey,
): Promise<CryptoKey> {
  const pkcs8 = await openBytes(vaultKey, sealed);
  return crypto.subtle.importKey('pkcs8', pkcs8, { name: 'ECDH', namedCurve: 'P-256' },
    true, ['deriveKey', 'deriveBits']);
}

// ---- conversation keys ----------------------------------------------------------

export async function makeConversationKey(): Promise<CryptoKey> {
  // Extractable so it can be wrapped for every member.
  return crypto.subtle.generateKey({ name: 'AES-GCM', length: 256 }, true,
    ['encrypt', 'decrypt']);
}

async function wrapKeyFor(peerSpkiB64: string, myPrivate: CryptoKey, conversationId: string,
  rawKey: ArrayBuffer): Promise<Sealed> {
  const peer = await crypto.subtle.importKey('spki', fromBase64(peerSpkiB64),
    { name: 'ECDH', namedCurve: 'P-256' }, false, []);
  const ecdh = await crypto.subtle.deriveBits(
    { name: 'ECDH', public: peer }, myPrivate, 256);
  const hkdf = await crypto.subtle.importKey('raw', ecdh, 'HKDF', false, ['deriveKey']);
  const wrapKey = await crypto.subtle.deriveKey(
    { name: 'HKDF', hash: 'SHA-256', salt: new TextEncoder().encode(conversationId),
      info: new TextEncoder().encode('ether-chat-ck') },
    hkdf, { name: 'AES-GCM', length: 256 }, false, ['encrypt', 'decrypt']);
  return sealBytes(wrapKey, new Uint8Array(rawKey));
}

// Wraps one conversation key for one member identity.
export async function wrapConversationKey(
  conversationKey: CryptoKey, peerSpkiB64: string, myPrivate: CryptoKey,
  conversationId: string,
): Promise<Sealed> {
  const raw = await crypto.subtle.exportKey('raw', conversationKey);
  return wrapKeyFor(peerSpkiB64, myPrivate, conversationId, raw);
}

export async function unwrapConversationKey(
  sealed: Sealed, wrappedBySpkiB64: string, myPrivate: CryptoKey, conversationId: string,
): Promise<CryptoKey> {
  const wrappedBy = await crypto.subtle.importKey('spki', fromBase64(wrappedBySpkiB64),
    { name: 'ECDH', namedCurve: 'P-256' }, false, []);
  const ecdh = await crypto.subtle.deriveBits(
    { name: 'ECDH', public: wrappedBy }, myPrivate, 256);
  const hkdf = await crypto.subtle.importKey('raw', ecdh, 'HKDF', false, ['deriveKey']);
  const wrapKey = await crypto.subtle.deriveKey(
    { name: 'HKDF', hash: 'SHA-256', salt: new TextEncoder().encode(conversationId),
      info: new TextEncoder().encode('ether-chat-ck') },
    hkdf, { name: 'AES-GCM', length: 256 }, false, ['encrypt', 'decrypt']);
  const raw = await openBytes(wrapKey, sealed);
  // Extractable: re-wrapping for members (rotations, top-ups, leaving)
  // exports the raw key to wrap it for peers.
  return crypto.subtle.importKey('raw', raw, { name: 'AES-GCM', length: 256 },
    true, ['encrypt', 'decrypt']);
}

// ---- messages -------------------------------------------------------------------

export function messageAad(conversationId: string): Uint8Array<ArrayBuffer> {
  return new TextEncoder().encode('ether-chat:' + conversationId);
}

export async function sealMessage(
  conversationKey: CryptoKey, conversationId: string, text: string,
): Promise<Sealed> {
  return sealBytes(conversationKey, new TextEncoder().encode(text),
    messageAad(conversationId));
}

export async function openMessage(
  conversationKey: CryptoKey, conversationId: string, sealed: Sealed,
): Promise<string> {
  return new TextDecoder().decode(
    await openBytes(conversationKey, sealed, messageAad(conversationId)));
}

// ---- fingerprints ---------------------------------------------------------------

// Eyeball-verification hash of a public key (SHA-256, hex, grouped by 4).
export async function fingerprint(spkiB64: string): Promise<string> {
  const digest = new Uint8Array(
    await crypto.subtle.digest('SHA-256', fromBase64(spkiB64)));
  const hex = [...digest].map((b) => b.toString(16).padStart(2, '0')).join('');
  return (hex.slice(0, 32).match(/.{4}/g) ?? []).join('-');
}
