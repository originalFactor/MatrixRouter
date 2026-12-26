import { Buffer } from "buffer";
import { crypto as hostCrypto } from "matrixrouter";

const host = hostCrypto || {};

function toBuffer(value) {
  if (value instanceof Uint8Array) return Buffer.from(value.buffer, value.byteOffset, value.byteLength);
  return Buffer.from(value || 0);
}

function crcTable() {
  const result = new Uint32Array(256);
  for (let n = 0; n < 256; ++n) {
    let value = n;
    for (let bit = 0; bit < 8; ++bit) value = value & 1 ? 0xedb88320 ^ (value >>> 1) : value >>> 1;
    result[n] = value;
  }
  return result;
}

let table;
function crc32(data, previous = 0) {
  table ||= crcTable();
  const bytes = typeof data === "string" ? Buffer.from(data) : toBuffer(data);
  let crc = previous ^ -1;
  for (let index = 0; index < bytes.length; ++index) crc = table[(crc ^ bytes[index]) & 0xff] ^ (crc >>> 8);
  return (crc ^ -1) >>> 0;
}

function gzip(data) {
  if (typeof host.gzip !== "function") throw new Error("matrixrouter.crypto.gzip is unavailable");
  return toBuffer(host.gzip(toBuffer(data)));
}

function gunzip(data) {
  if (typeof host.gunzip !== "function") throw new Error("matrixrouter.crypto.gunzip is unavailable");
  return toBuffer(host.gunzip(toBuffer(data)));
}

export { crc32, gunzip, gzip };
