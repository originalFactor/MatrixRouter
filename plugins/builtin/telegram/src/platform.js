import { crypto, net, timer } from "matrixrouter";

export const hostCrypto = crypto || {};

export function requireCrypto(name) {
  const fn = hostCrypto[name];
  if (typeof fn !== "function") {
    throw codedError("TELEGRAM_PLATFORM_UNSUPPORTED", `matrixrouter.crypto.${name} is unavailable`);
  }
  return fn;
}

export function codedError(code, message, details) {
  const error = new Error(message);
  error.code = code;
  if (details !== undefined) error.details = details;
  return error;
}

class SocketAdapter {
  constructor(socket) {
    this.socket = socket;
    this.listeners = new Map();
    this.closed = false;
    socket.onData?.((chunk) => this.emit("data", chunk));
    socket.onError?.((error) => this.emit("error", error));
    socket.onClose?.(() => {
      this.closed = true;
      this.emit("close");
    });
  }

  on(event, callback) {
    const list = this.listeners.get(event) || [];
    list.push(callback);
    this.listeners.set(event, list);
    return this;
  }

  once(event, callback) {
    const wrapper = (...args) => {
      this.off(event, wrapper);
      callback(...args);
    };
    return this.on(event, wrapper);
  }

  off(event, callback) {
    const list = this.listeners.get(event);
    if (!list) return this;
    this.listeners.set(event, list.filter((item) => item !== callback));
    return this;
  }

  emit(event, value) {
    for (const callback of this.listeners.get(event) || []) callback(value);
  }

  write(bytes) {
    if (this.closed) throw codedError("TELEGRAM_SOCKET_CLOSED", "Telegram socket is closed");
    return this.socket.write(bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes));
  }

  destroy() {
    if (this.closed) return;
    this.closed = true;
    this.socket.close?.();
  }

  unref() {}
  setNoDelay() {}
  setKeepAlive() {}
}

function concatBytes(left, right) {
  const out = new Uint8Array(left.length + right.length);
  out.set(left, 0);
  out.set(right, left.length);
  return out;
}

async function writeBytes(socket, bytes) {
  const result = socket.write(bytes);
  if (result && typeof result.then === "function") await result;
}

async function readExact(socket, state, length) {
  while (state.buffer.length < length) {
    const chunk = await socket.read();
    if (!chunk) throw codedError("TELEGRAM_PROXY_CLOSED", "proxy closed during SOCKS5 handshake");
    state.buffer = concatBytes(state.buffer, chunk instanceof Uint8Array ? chunk : new Uint8Array(chunk));
  }
  const result = state.buffer.slice(0, length);
  state.buffer = state.buffer.slice(length);
  return result;
}

function asciiBytes(value) {
  const text = String(value);
  const out = new Uint8Array(text.length);
  for (let i = 0; i < text.length; ++i) out[i] = text.charCodeAt(i) & 0xff;
  return out;
}

async function socks5Connect(socket, targetHost, targetPort, proxy) {
  const methods = proxy.username || proxy.password ? [0x00, 0x02] : [0x00];
  await writeBytes(socket, Uint8Array.from([0x05, methods.length, ...methods]));
  const state = { buffer: new Uint8Array(0) };
  const greeting = await readExact(socket, state, 2);
  if (greeting[0] !== 0x05 || greeting[1] === 0xff) {
    throw codedError("PROXY_AUTH_FAILED", "SOCKS5 proxy rejected authentication methods");
  }
  if (greeting[1] === 0x02) {
    const user = asciiBytes(proxy.username || "");
    const password = asciiBytes(proxy.password || "");
    if (user.length > 255 || password.length > 255) {
      throw codedError("PROXY_INVALID", "SOCKS5 username/password is too long");
    }
    await writeBytes(socket, Uint8Array.from([0x01, user.length, ...user, password.length, ...password]));
    const auth = await readExact(socket, state, 2);
    if (auth[1] !== 0x00) throw codedError("PROXY_AUTH_FAILED", "SOCKS5 proxy authentication failed");
  } else if (greeting[1] !== 0x00) {
    throw codedError("PROXY_AUTH_FAILED", "SOCKS5 proxy selected an unsupported method");
  }
  const host = asciiBytes(targetHost);
  if (host.length === 0 || host.length > 255) throw codedError("PROXY_INVALID", "SOCKS5 target host is invalid");
  await writeBytes(socket, Uint8Array.from([
    0x05, 0x01, 0x00, 0x03, host.length, ...host,
    (targetPort >> 8) & 0xff, targetPort & 0xff,
  ]));
  const response = await readExact(socket, state, 4);
  if (response[0] !== 0x05 || response[1] !== 0x00) {
    throw codedError("PROXY_CONNECT_FAILED", `SOCKS5 proxy connect failed (${response[1]})`);
  }
  let addressLength = 0;
  if (response[3] === 0x01) addressLength = 4;
  else if (response[3] === 0x04) addressLength = 16;
  else if (response[3] === 0x03) addressLength = (await readExact(socket, state, 1))[0];
  else throw codedError("PROXY_CONNECT_FAILED", "SOCKS5 proxy returned an invalid address type");
  await readExact(socket, state, addressLength + 2);
}

export class HostTransport {
  constructor(proxy, timeoutMs) {
    this.proxy = proxy;
    this.timeoutMs = timeoutMs;
  }

  async connect({ host, port }) {
    if (!net || typeof net.connect !== "function") {
      throw codedError("TELEGRAM_NET_UNAVAILABLE", "matrixrouter.net.connect is unavailable");
    }
    if (this.proxy?.type === "mtproxy") {
      throw codedError("PROXY_UNSUPPORTED", "MTProxy is not implemented by this transport");
    }
    const socket = await net.connect({ host, port, timeoutMs: this.timeoutMs, proxy: this.proxy });
    if (this.proxy?.type === "socks5") {
      await socks5Connect(socket, host, port, this.proxy);
    }
    return new SocketAdapter(socket);
  }
}

export function wait(ms) {
  if (!timer || typeof timer.setTimeout !== "function") {
    throw codedError("TELEGRAM_TIMER_UNAVAILABLE", "matrixrouter.timer.setTimeout is unavailable");
  }
  return new Promise((resolve) => timer.setTimeout(resolve, ms));
}
