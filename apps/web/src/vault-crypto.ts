// Vault crypto: zero-knowledge helpers around WebCrypto. The vault key is
// derived from the master password with PBKDF2 and never leaves this module's
// caller (kept in tab memory only); the server stores ciphertext exclusively.

const ITERATIONS = 600000;
const CHECK_PLAINTEXT = 'ether-vault-check-v1';

export interface Sealed {
  blob: string; // base64 ciphertext
  iv: string;   // base64 nonce
}

export function toBase64(bytes: Uint8Array): string {
  let binary = '';
  for (const byte of bytes) binary += String.fromCharCode(byte);
  return btoa(binary);
}

export function fromBase64(text: string): Uint8Array<ArrayBuffer> {
  const binary = atob(text);
  const out = new Uint8Array(binary.length);
  for (let i = 0; i < binary.length; i++) out[i] = binary.charCodeAt(i);
  return out;
}

export function randomSaltHex(): string {
  const bytes = new Uint8Array(16);
  crypto.getRandomValues(bytes);
  return [...bytes].map((b) => b.toString(16).padStart(2, '0')).join('');
}

// `extractable` is needed only to wrap the raw key under a recovery code;
// day-to-day keys stay non-exportable. `iterations` must be the vault row's
// stored count — the server accepts other values than our default, and a
// hardcode here locks those accounts out with "wrong password" forever.
export async function deriveKey(
  master: string, saltHex: string, extractable = false, iterations = ITERATIONS,
): Promise<CryptoKey> {
  const material = await crypto.subtle.importKey(
    'raw', new TextEncoder().encode(master), 'PBKDF2', false, ['deriveKey']);
  const salt = new Uint8Array(saltHex.match(/.{2}/g)!.map((h) => parseInt(h, 16)));
  return crypto.subtle.deriveKey(
    { name: 'PBKDF2', salt, iterations, hash: 'SHA-256' },
    material,
    { name: 'AES-GCM', length: 256 },
    extractable,
    ['encrypt', 'decrypt']);
}

// Optional AAD binds ciphertext to context (chat uses the conversation id).
export async function sealBytes(
  key: CryptoKey, plaintext: Uint8Array<ArrayBuffer>, aad?: Uint8Array<ArrayBuffer>,
): Promise<Sealed> {
  const iv = crypto.getRandomValues(new Uint8Array(12));
  const params: AesGcmParams = { name: 'AES-GCM', iv };
  if (aad != null) params.additionalData = aad;
  const ciphertext = await crypto.subtle.encrypt(params, key, plaintext);
  return { blob: toBase64(new Uint8Array(ciphertext)), iv: toBase64(iv) };
}

export async function openBytes(
  key: CryptoKey, sealed: Sealed, aad?: Uint8Array<ArrayBuffer>,
): Promise<Uint8Array<ArrayBuffer>> {
  const params: AesGcmParams = { name: 'AES-GCM', iv: fromBase64(sealed.iv) };
  if (aad != null) params.additionalData = aad;
  const plaintext = await crypto.subtle.decrypt(params, key, fromBase64(sealed.blob));
  return new Uint8Array(plaintext);
}

export async function importKeyBytes(bytes: Uint8Array<ArrayBuffer>): Promise<CryptoKey> {
  return crypto.subtle.importKey('raw', bytes, { name: 'AES-GCM', length: 256 },
    false, ['encrypt', 'decrypt']);
}

export async function seal(
  key: CryptoKey, plaintext: string, aad?: string,
): Promise<Sealed> {
  const aadBytes = aad == null ? undefined : new TextEncoder().encode(aad);
  return sealBytes(key, new TextEncoder().encode(plaintext), aadBytes);
}

export async function open(key: CryptoKey, sealed: Sealed, aad?: string): Promise<string> {
  const aadBytes = aad == null ? undefined : new TextEncoder().encode(aad);
  return new TextDecoder().decode(await openBytes(key, sealed, aadBytes));
}

// The check blob lets the client verify a derived key without the server
// learning anything: seal a known constant at setup, try to open it on unlock.
export async function makeCheckBlob(key: CryptoKey): Promise<Sealed> {
  return seal(key, CHECK_PLAINTEXT);
}

export async function checkKey(key: CryptoKey, checkBlob: Sealed): Promise<boolean> {
  try {
    return (await open(key, checkBlob)) === CHECK_PLAINTEXT;
  } catch {
    return false;
  }
}

// Random password generator for new entries (unambiguous alphabet: no 0O1lI).
const UPPER = 'ABCDEFGHJKLMNPQRSTUVWXYZ';
const LOWER = 'abcdefghijkmnopqrstuvwxyz';
const DIGITS = '23456789';
const SYMBOLS = '!@#$%^&*()-_=';

// Rejection sampling keeps every character equally likely: a raw byte would
// bias the first 256 % length letters (modulo bias).
function randomIndex(length: number): number {
  const limit = 256 - (256 % length);
  const byte = new Uint8Array(1);
  do {
    crypto.getRandomValues(byte);
  } while (byte[0] >= limit);
  return byte[0] % length;
}

export function generatePassword(length = 20, symbols = true): string {
  const alphabet = symbols ? UPPER + LOWER + DIGITS + SYMBOLS : UPPER + LOWER + DIGITS;
  let out = '';
  for (let i = 0; i < length; i += 1) out += alphabet[randomIndex(alphabet.length)];
  return out;
}

// One-time recovery code: unambiguous uppercase+digits only (~99 bits for 20
// chars), displayed in groups of four. Typing normalizes away separators and
// case, so grouping differences do not matter.
const CODE_ALPHABET = '23456789ABCDEFGHJKMNPQRSTUVWXYZ';

export function generateRecoveryCode(): string {
  let raw = '';
  for (let i = 0; i < 20; i += 1) raw += CODE_ALPHABET[randomIndex(CODE_ALPHABET.length)];
  return (raw.match(/.{4}/g) ?? []).join('-');
}

export function normalizeRecoveryCode(text: string): string {
  return text.replace(/[\s-]/g, '').toUpperCase();
}

// Wrapping the raw vault key under a key derived from the recovery code is
// what makes lost-master-password recovery possible without the server ever
// holding anything it could decrypt with.
export async function wrapVaultKey(
  vaultKey: CryptoKey, code: string, saltHex: string,
): Promise<Sealed> {
  const wrap = await deriveKey(normalizeRecoveryCode(code), saltHex);
  return sealBytes(wrap, new Uint8Array(await crypto.subtle.exportKey('raw', vaultKey)));
}

export async function unwrapVaultKey(
  sealed: Sealed, code: string, saltHex: string,
): Promise<CryptoKey> {
  const wrap = await deriveKey(normalizeRecoveryCode(code), saltHex);
  return importKeyBytes(await openBytes(wrap, sealed));
}
