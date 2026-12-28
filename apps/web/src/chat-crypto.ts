// Chat E2EE primitives: one ECDH P-256 identity per user, held in memory for
// the page session only — the private key is recovered from the server copy
// sealed under the vault key (see chat-session.ts). Conversation keys are
// AES-GCM, wrapped per member via ECDH; the server only ever sees opaque
// blobs. Message bodies carry the key era they were sealed under.

import { fromBase64, openBytes, sealBytes, toBase64 } from './vault-crypto';
import type { Sealed } from './vault-crypto';

export interface ChatIdentity {
  userId: string;
  privateKey: CryptoKey; // ECDH P-256, extractable only for vault sync
  publicKeySpki: string; // base64
}

export async function generateIdentity(userId: string): Promise<ChatIdentity> {
  const pair = await crypto.subtle.generateKey({ name: 'ECDH', namedCurve: 'P-256' },
    true, ['deriveKey', 'deriveBits']);
  const spki = new Uint8Array(await crypto.subtle.exportKey('spki', pair.publicKey));
  return { userId, privateKey: pair.privateKey, publicKeySpki: toBase64(spki) };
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
  // Extractable: writing a new era exports the raw key to wrap it for peers.
  return crypto.subtle.importKey('raw', raw, { name: 'AES-GCM', length: 256 },
    true, ['encrypt', 'decrypt']);
}

// ---- messages -------------------------------------------------------------------

function messageAad(conversationId: string): Uint8Array<ArrayBuffer> {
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

// Attachments seal under the same era key as the bodies they travel with,
// bound to the conversation so ciphertext cannot be replayed elsewhere.
export async function sealAttachment(
  conversationKey: CryptoKey, conversationId: string, bytes: Uint8Array<ArrayBuffer>,
): Promise<Sealed> {
  return sealBytes(conversationKey, bytes, messageAad(conversationId));
}

export async function openAttachment(
  conversationKey: CryptoKey, conversationId: string, sealed: Sealed,
): Promise<Uint8Array<ArrayBuffer>> {
  return openBytes(conversationKey, sealed, messageAad(conversationId));
}

// Call signaling seals under its own AAD so a message body can never be
// replayed as a signal (or vice versa) — the server relays the blob blind.
function callAad(conversationId: string): Uint8Array<ArrayBuffer> {
  return new TextEncoder().encode('ether-call:' + conversationId);
}

export async function sealCallSignal(
  conversationKey: CryptoKey, conversationId: string, bytes: Uint8Array<ArrayBuffer>,
): Promise<Sealed> {
  return sealBytes(conversationKey, bytes, callAad(conversationId));
}

export async function openCallSignal(
  conversationKey: CryptoKey, conversationId: string, sealed: Sealed,
): Promise<Uint8Array<ArrayBuffer>> {
  return openBytes(conversationKey, sealed, callAad(conversationId));
}

// Public SPKI belonging to a private key: the JWK export of an EC private
// key carries its public point, so sessions can verify the server's row.
export async function publicKeySpkiOf(privateKey: CryptoKey): Promise<string> {
  const jwk = await crypto.subtle.exportKey('jwk', privateKey);
  if (jwk.kty !== 'EC' || jwk.crv !== 'P-256' || jwk.x == null || jwk.y == null) {
    throw new Error('not an ECDH P-256 private key');
  }
  const pub = await crypto.subtle.importKey(
    'jwk', { kty: jwk.kty, crv: jwk.crv, x: jwk.x, y: jwk.y },
    { name: 'ECDH', namedCurve: 'P-256' }, true, []);
  return toBase64(new Uint8Array(await crypto.subtle.exportKey('spki', pub)));
}

// ---- fingerprints ---------------------------------------------------------------

// Eyeball-verification hash of a public key (SHA-256, hex, grouped by 4).
export async function fingerprint(spkiB64: string): Promise<string> {
  const digest = new Uint8Array(
    await crypto.subtle.digest('SHA-256', fromBase64(spkiB64)));
  const hex = [...digest].map((b) => b.toString(16).padStart(2, '0')).join('');
  return (hex.slice(0, 32).match(/.{4}/g) ?? []).join('-');
}
