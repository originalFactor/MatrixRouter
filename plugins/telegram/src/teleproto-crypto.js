import { Buffer } from "buffer";
import { crypto as hostCrypto } from "matrixrouter";

const host = hostCrypto || {};

function requireHost(name) {
  const fn = host[name];
  if (typeof fn !== "function") throw new Error(`matrixrouter.crypto.${name} is unavailable`);
  return fn;
}

function toUint8(value) {
  if (value instanceof Uint8Array) return value;
  if (value && value.buffer instanceof ArrayBuffer) {
    return new Uint8Array(value.buffer, value.byteOffset || 0, value.byteLength);
  }
  return new Uint8Array(value || 0);
}

function toBuffer(value) {
  const bytes = toUint8(value);
  return Buffer.from(bytes.buffer, bytes.byteOffset, bytes.byteLength);
}

const digestFunctions = {
  md5: "md5",
  sha1: "sha1",
  sha256: "sha256",
  sha384: "sha384",
  sha512: "sha512",
};
const hmacFunctions = {
  sha1: "hmacSha1",
  sha256: "hmacSha256",
  sha512: "hmacSha512",
};

function hash(algorithm, data) {
  const name = String(algorithm).toLowerCase();
  return toBuffer(requireHost(digestFunctions[name])(toUint8(data)));
}

function hmac(algorithm, key, data) {
  const name = String(algorithm).toLowerCase();
  return toBuffer(requireHost(hmacFunctions[name])(toUint8(key), toUint8(data)));
}

function collectHasher(finalize) {
  let chunks = [];
  const wrapped = {
    update(data) {
      chunks.push(toBuffer(data));
      return wrapped;
    },
    digest() {
      const result = finalize(Buffer.concat(chunks));
      chunks = [];
      return result;
    },
  };
  return wrapped;
}

function createHash(algorithm) {
  return collectHasher((data) => hash(algorithm, data));
}

function createHmac(algorithm, key) {
  return collectHasher((data) => hmac(algorithm, key, data));
}

function randomBytes(count) {
  return toBuffer(requireHost("randomBytes")(count));
}

function randomInt(max) {
  const limit = Number(max);
  if (!Number.isSafeInteger(limit) || limit <= 0) throw new Error("randomInt max must be positive");
  const range = 0x100000000;
  const cutoff = range - (range % limit);
  for (;;) {
    const bytes = toUint8(requireHost("randomBytes")(4));
    const value = ((bytes[0] * 0x1000000) + (bytes[1] << 16) + (bytes[2] << 8) + bytes[3]) >>> 0;
    if (value < cutoff) return value % limit;
  }
}

function randomFill(buffer, offset = 0, length = buffer.length - offset) {
  const bytes = randomBytes(length);
  toUint8(buffer).set(bytes, offset);
}

async function pbkdf2(password, salt, iterations, length, digest) {
  if (String(digest).toLowerCase() !== "sha512") throw new Error("only sha512 is supported");
  return toBuffer(await requireHost("pbkdf2Sha512")(
    toUint8(password), toUint8(salt), iterations, length,
  ));
}

function pbkdf2Sync(password, salt, iterations, length, digest) {
  if (String(digest).toLowerCase() !== "sha512") throw new Error("only sha512 is supported");
  const blockSize = 64;
  const blocks = Math.ceil(length / blockSize);
  const output = Buffer.alloc(blocks * blockSize);
  for (let block = 1; block <= blocks; ++block) {
    const suffix = Buffer.from([(block >>> 24) & 0xff, (block >>> 16) & 0xff, (block >>> 8) & 0xff, block & 0xff]);
    let u = hmac("sha512", password, Buffer.concat([toBuffer(salt), suffix]));
    const t = Buffer.from(u);
    for (let i = 1; i < iterations; ++i) {
      u = hmac("sha512", password, u);
      for (let j = 0; j < blockSize; ++j) t[j] ^= u[j];
    }
    t.copy(output, (block - 1) * blockSize);
  }
  return output.subarray(0, length);
}

function aesIge(key) {
  const keyBytes = toBuffer(key);
  return {
    backend: "matrixrouter",
    encrypt(data, iv) {
      return toBuffer(requireHost("aesIgeEncrypt")(toUint8(data), keyBytes, toUint8(iv)));
    },
    decrypt(data, iv) {
      return toBuffer(requireHost("aesIgeDecrypt")(toUint8(data), keyBytes, toUint8(iv)));
    },
    dispose() {},
  };
}

function incrementCounter(counter) {
  for (let i = counter.length - 1; i >= 0; --i) {
    counter[i] = (counter[i] + 1) & 0xff;
    if (counter[i] !== 0) break;
  }
}

function aesCtr(key, iv) {
  const keyBytes = toBuffer(key);
  const counter = Buffer.from(toUint8(iv));
  let pending = Buffer.alloc(0);
  let pendingOffset = 0;
  return {
    update(data) {
      const input = toBuffer(data);
      const output = Buffer.alloc(input.length);
      let inputOffset = 0;
      while (inputOffset < input.length) {
        if (pendingOffset >= pending.length) {
          pending = toBuffer(requireHost("aesCtr")(new Uint8Array(16), keyBytes, counter));
          pendingOffset = 0;
          incrementCounter(counter);
        }
        const count = Math.min(input.length - inputOffset, pending.length - pendingOffset);
        for (let i = 0; i < count; ++i) {
          output[inputOffset + i] = input[inputOffset + i] ^ pending[pendingOffset + i];
        }
        inputOffset += count;
        pendingOffset += count;
      }
      return output;
    },
    dispose() {},
  };
}

function createCipher(algorithm, key, iv) {
  if (!/^aes-(128|192|256)-ctr$/i.test(String(algorithm))) throw new Error("unsupported cipher");
  const state = aesCtr(key, iv);
  return { update: (data) => state.update(data), final: () => Buffer.alloc(0) };
}

function createDecipher(algorithm, key, iv) {
  return createCipher(algorithm, key, iv);
}

function gcd(a, b) {
  let left = BigInt(a);
  let right = BigInt(b);
  while (right !== 0n) [left, right] = [right, left % right];
  return left < 0n ? -left : left;
}

function modPow(base, exponent, modulus) {
  let result = 1n;
  let value = ((BigInt(base) % BigInt(modulus)) + BigInt(modulus)) % BigInt(modulus);
  let power = BigInt(exponent);
  const mod = BigInt(modulus);
  while (power > 0n) {
    if (power & 1n) result = (result * value) % mod;
    value = (value * value) % mod;
    power >>= 1n;
  }
  return result;
}

function pollardRho(value) {
  const n = BigInt(value);
  if (n % 2n === 0n) return 2n;
  for (let c = 1n; c < 64n; ++c) {
    let x = 2n;
    let y = 2n;
    let d = 1n;
    const step = (v) => (v * v + c) % n;
    for (let i = 0; i < 200000 && d === 1n; ++i) {
      x = step(x);
      y = step(step(y));
      d = gcd(x > y ? x - y : y - x, n);
    }
    if (d > 1n && d < n) return d;
  }
  throw new Error("failed to factor integer");
}

function factor(value) {
  const n = BigInt(value);
  const p = pollardRho(n);
  return { p, q: n / p };
}

function probablePrime(value) {
  const n = BigInt(value);
  if (n < 2n) return false;
  for (const prime of [2n, 3n, 5n, 7n, 11n, 13n, 17n, 19n, 23n, 29n, 31n, 37n]) {
    if (n === prime) return true;
    if (n % prime === 0n) return false;
  }
  let d = n - 1n;
  let s = 0;
  while ((d & 1n) === 0n) { d >>= 1n; ++s; }
  for (const base of [2n, 3n, 5n, 7n, 11n, 13n, 17n, 19n]) {
    if (base >= n) continue;
    let x = modPow(base, d, n);
    if (x === 1n || x === n - 1n) continue;
    let witness = true;
    for (let r = 1; r < s; ++r) {
      x = (x * x) % n;
      if (x === n - 1n) { witness = false; break; }
    }
    if (witness) return false;
  }
  return true;
}

function isSafePrime(value) {
  const n = BigInt(value);
  return probablePrime(n) && probablePrime((n - 1n) / 2n);
}

function rsaPublicKey(pem) {
  const key = requireHost("rsaPublicKey")(String(pem));
  return { n: toBuffer(key.modulus), e: toBuffer(key.exponent) };
}

function x25519PublicKey() {
  throw new Error("x25519 is unavailable without MTProxy support");
}

export {
  aesCtr,
  aesIge,
  createCipher,
  createDecipher,
  createHash,
  createHmac,
  factor,
  gcd,
  hash,
  hmac,
  isSafePrime,
  modPow,
  pbkdf2,
  pbkdf2Sync,
  randomBytes,
  randomFill,
  randomInt,
  rsaPublicKey,
  x25519PublicKey,
};
