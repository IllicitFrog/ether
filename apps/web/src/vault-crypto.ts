// Vault crypto: zero-knowledge helpers around WebCrypto. The vault key is
// derived from the master password with PBKDF2 and never leaves this module's
// caller (kept in tab memory only); the server stores ciphertext exclusively.

const ITERATIONS = 600000;
const CHECK_PLAINTEXT = 'ether-vault-check-v1';

export interface Sealed {
  blob: string; // base64 ciphertext
  iv: string;   // base64 nonce
}

function toBase64(bytes: Uint8Array): string {
  let binary = '';
  for (const byte of bytes) binary += String.fromCharCode(byte);
  return btoa(binary);
}

function fromBase64(text: string): Uint8Array<ArrayBuffer> {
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

export async function deriveKey(master: string, saltHex: string): Promise<CryptoKey> {
  const material = await crypto.subtle.importKey(
    'raw', new TextEncoder().encode(master), 'PBKDF2', false, ['deriveKey']);
  const salt = new Uint8Array(saltHex.match(/.{2}/g)!.map((h) => parseInt(h, 16)));
  return crypto.subtle.deriveKey(
    { name: 'PBKDF2', salt, iterations: ITERATIONS, hash: 'SHA-256' },
    material,
    { name: 'AES-GCM', length: 256 },
    false,
    ['encrypt', 'decrypt']);
}

export async function seal(key: CryptoKey, plaintext: string): Promise<Sealed> {
  const iv = crypto.getRandomValues(new Uint8Array(12));
  const ciphertext = await crypto.subtle.encrypt(
    { name: 'AES-GCM', iv }, key, new TextEncoder().encode(plaintext));
  return { blob: toBase64(new Uint8Array(ciphertext)), iv: toBase64(iv) };
}

export async function open(key: CryptoKey, sealed: Sealed): Promise<string> {
  const plaintext = await crypto.subtle.decrypt(
    { name: 'AES-GCM', iv: fromBase64(sealed.iv) }, key, fromBase64(sealed.blob));
  return new TextDecoder().decode(plaintext);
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

// Random password generator for new entries.
const ALPHABET = 'ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz23456789!@#$%^&*()-_=+';

export function generatePassword(length = 20): string {
  const bytes = new Uint8Array(length);
  crypto.getRandomValues(bytes);
  let out = '';
  for (const byte of bytes) out += ALPHABET[byte % ALPHABET.length];
  return out;
}
