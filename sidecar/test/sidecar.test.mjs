import test from "node:test";
import assert from "node:assert/strict";
import http from "node:http";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";

import { Sidecar, SidecarError, extractPath } from "../src/sidecar.mjs";

function listen(server) {
  return new Promise((resolve) => server.listen(0, "127.0.0.1", () => resolve(server.address().port)));
}

function closeServer(server) {
  return new Promise((resolve) => server.close(resolve));
}

async function readBody(req) {
  const chunks = [];
  for await (const c of req) chunks.push(c);
  const text = Buffer.concat(chunks).toString("utf8");
  if (!text) return {};
  try {
    return JSON.parse(text);
  } catch {
    return { raw: text };
  }
}

function sendJson(res, status, body) {
  res.writeHead(status, { "content-type": "application/json" });
  res.end(body === undefined ? "" : JSON.stringify(body));
}

function makeGateway() {
  const state = {
    tasks: [],
    claims: [],
    results: [],
    heartbeats: [],
    claimCount: 0,
    failResults: 0,
    resultStatus: 200,
    heartbeatStatus: 200,
    serverVersion: "0.1.0",
  };
  const server = http.createServer(async (req, res) => {
    const url = new URL(req.url, "http://127.0.0.1");
    if (req.headers["x-sidecar-token"] !== "test-token") {
      sendJson(res, 401, { error: { code: "unauthorized", message: "bad token" } });
      return;
    }
    if (url.pathname === "/internal/sidecar/heartbeat" && req.method === "POST") {
      const body = await readBody(req);
      state.heartbeats.push(body);
      if (state.heartbeatStatus !== 200) {
        sendJson(res, state.heartbeatStatus, { error: { code: "test_error" } });
        return;
      }
      sendJson(res, 200, {
        ok: true,
        server_version: state.serverVersion,
        claim_lease_seconds: 60,
      });
      return;
    }
    if (url.pathname === "/internal/sidecar/tasks/claim" && req.method === "POST") {
      await readBody(req);
      state.claimCount++;
      if (state.tasks.length === 0) {
        res.writeHead(204);
        res.end();
        return;
      }
      const task = state.tasks.shift();
      state.claims.push(task);
      sendJson(res, 200, task);
      return;
    }
    const m = /^\/internal\/sidecar\/tasks\/([^/]+)\/result$/.exec(url.pathname);
    if (m && req.method === "POST") {
      const body = await readBody(req);
      state.results.push({ taskId: m[1], body });
      if (state.resultStatus === 404) {
        sendJson(res, 404, { error: { code: "task_not_found" } });
        return;
      }
      if (state.failResults > 0) {
        state.failResults--;
        sendJson(res, 503, { error: { code: "unavailable" } });
        return;
      }
      if (state.resultStatus !== 200) {
        sendJson(res, state.resultStatus, { error: { code: "test_error" } });
        return;
      }
      sendJson(res, 200, { ok: true, applied: true });
      return;
    }
    sendJson(res, 404, { error: { code: "not_found" } });
  });
  return { server, state };
}

function makeProvider() {
  const state = { requests: [], count: 0 };
  const server = http.createServer(async (req, res) => {
    const body = await readBody(req);
    state.requests.push({
      url: req.url,
      method: req.method,
      headers: req.headers,
      body,
    });
    state.count++;
    if (req.url === "/checkin") {
      sendJson(res, 200, { data: { checked_in: true, id: "ci-1" } });
      return;
    }
    if (req.url === "/balance") {
      sendJson(res, 200, { data: { balance: 12.5 }, currency: "CNY" });
      return;
    }
    if (req.url === "/fail500") {
      sendJson(res, 500, { error: "boom" });
      return;
    }
    sendJson(res, 404, { error: "not found" });
  });
  return { server, state };
}

function makeTask(id, type, providerBase, overrides = {}) {
  return {
    task_id: id,
    idempotency_key: overrides.idem || `idem-${id}`,
    task_type: type,
    account_id: "acct-1",
    provider_key_id: "pk-1",
    auth_style: overrides.authStyle || "bearer",
    secret: overrides.secret || "sk-secret",
    request: {
      url: `${providerBase}${overrides.path || (type === "checkin" ? "/checkin" : "/balance")}`,
      method: type === "checkin" ? "POST" : "GET",
      headers: { "X-Custom": "yes" },
      body: type === "checkin" ? { hello: "world" } : null,
      response_path:
        overrides.responsePath !== undefined
          ? overrides.responsePath
          : type === "checkin"
            ? "data.checked_in"
            : "data.balance",
      scale: overrides.scale !== undefined ? overrides.scale : type === "balance" ? 1000000 : undefined,
      currency: "CNY",
    },
  };
}

function tempStatePath(t) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "mr-sidecar-"));
  t.after(() => fs.rmSync(dir, { recursive: true, force: true }));
  return path.join(dir, "state.json");
}

function makeSidecar(gatewayPort, statePath, extra = {}) {
  return new Sidecar({
    gatewayUrl: `http://127.0.0.1:${gatewayPort}`,
    token: "test-token",
    statePath,
    pollMs: 10,
    log: () => {},
    ...extra,
  });
}

test("extractPath supports dotted paths and array indexes", () => {
  const obj = { data: { items: [{ value: 7 }], balance: 3.5 } };
  assert.equal(extractPath(obj, "data.balance"), 3.5);
  assert.equal(extractPath(obj, "data.items[0].value"), 7);
  assert.equal(extractPath(obj, "data.missing"), undefined);
  assert.deepEqual(extractPath(obj, ""), obj);
});

test("executes check-in and balance tasks, applies auth/extraction, reports results", async (t) => {
  const gateway = makeGateway();
  const provider = makeProvider();
  const gp = await listen(gateway.server);
  const pp = await listen(provider.server);
  t.after(async () => {
    await closeServer(gateway.server);
    await closeServer(provider.server);
  });
  const base = `http://127.0.0.1:${pp}`;
  gateway.state.tasks.push(
    makeTask("task-1", "checkin", base, { secret: "sk-checkin" }),
    makeTask("task-2", "balance", base, { authStyle: "x-api-key", secret: "sk-balance" }),
  );
  const sidecar = makeSidecar(gp, tempStatePath(t));

  let r = await sidecar.runOnce();
  assert.equal(r.claimed, true);
  assert.equal(r.taskId, "task-1");
  assert.equal(r.ok, true);
  assert.equal(r.pending, 0);

  r = await sidecar.runOnce();
  assert.equal(r.claimed, true);
  assert.equal(r.taskId, "task-2");
  assert.equal(r.pending, 0);

  r = await sidecar.runOnce();
  assert.equal(r.claimed, false);
  assert.equal(gateway.state.claimCount, 3);

  const req1 = provider.state.requests[0];
  assert.equal(req1.method, "POST");
  assert.equal(req1.headers.authorization, "Bearer sk-checkin");
  assert.equal(req1.headers["x-custom"], "yes");
  assert.equal(req1.headers["idempotency-key"], "idem-task-1");
  assert.deepEqual(req1.body, { hello: "world" });

  const req2 = provider.state.requests[1];
  assert.equal(req2.method, "GET");
  assert.equal(req2.headers["x-api-key"], "sk-balance");
  assert.equal(req2.headers.authorization, undefined);

  assert.equal(gateway.state.results.length, 2);
  assert.equal(gateway.state.results[0].body.ok, true);
  assert.equal(gateway.state.results[0].body.result.checked_in, true);
  assert.equal(gateway.state.results[1].body.result.balance_micros, 12500000);
  assert.equal(gateway.state.results[1].body.result.currency, "CNY");
  assert.equal(gateway.state.results[1].body.idempotency_key, "idem-task-2");
});

test("restart replay of a claimed task does not repeat provider side effects", async (t) => {
  const gateway = makeGateway();
  const provider = makeProvider();
  const gp = await listen(gateway.server);
  const pp = await listen(provider.server);
  t.after(async () => {
    await closeServer(gateway.server);
    await closeServer(provider.server);
  });
  const base = `http://127.0.0.1:${pp}`;
  const task = makeTask("task-replay", "checkin", base);
  gateway.state.tasks.push(task, { ...task });
  const statePath = tempStatePath(t);

  const first = makeSidecar(gp, statePath);
  await first.runOnce();
  assert.equal(provider.state.count, 1);

  const second = makeSidecar(gp, statePath);
  const r = await second.runOnce();
  assert.equal(r.claimed, true);
  assert.equal(r.taskId, "task-replay");
  assert.equal(provider.state.count, 1, "provider must only be called once");
  assert.equal(gateway.state.results.length, 2, "result is replayed to the gateway");
  assert.equal(gateway.state.results[1].body.idempotency_key, "idem-task-replay");
});

test("stops claiming and bounds the local queue while the gateway rejects results", async (t) => {
  const gateway = makeGateway();
  const provider = makeProvider();
  const gp = await listen(gateway.server);
  const pp = await listen(provider.server);
  t.after(async () => {
    await closeServer(gateway.server);
    await closeServer(provider.server);
  });
  const base = `http://127.0.0.1:${pp}`;
  gateway.state.failResults = 1000;
  gateway.state.tasks.push(
    makeTask("t1", "checkin", base),
    makeTask("t2", "checkin", base),
    makeTask("t3", "checkin", base),
  );
  const sidecar = makeSidecar(gp, tempStatePath(t), { maxQueue: 2 });

  const r1 = await sidecar.runOnce();
  assert.equal(r1.claimed, true);
  assert.equal(r1.flushed, false);
  assert.equal(sidecar.pendingCount(), 1);
  assert.equal(gateway.state.claimCount, 1);

  const r2 = await sidecar.runOnce();
  assert.equal(r2.degraded, true);
  assert.equal(r2.claimed, false);
  const r3 = await sidecar.runOnce();
  assert.equal(r3.claimed, false);
  assert.equal(gateway.state.claimCount, 1, "no new claims while results are queued");
  assert.equal(sidecar.pendingCount(), 1);
  assert.ok(sidecar.pendingCount() <= sidecar.maxQueue);

  gateway.state.failResults = 0;
  const r4 = await sidecar.runOnce();
  assert.equal(r4.claimed, true);
  assert.equal(r4.taskId, "t2");
  assert.equal(sidecar.pendingCount(), 0);
  assert.equal(gateway.state.claimCount, 2);
});

test("fatal gateway auth errors stop the sidecar", async (t) => {
  const gateway = makeGateway();
  const gp = await listen(gateway.server);
  t.after(async () => {
    await closeServer(gateway.server);
  });
  const sidecar = makeSidecar(gp, tempStatePath(t), { token: "wrong-token" });
  await assert.rejects(
    () => sidecar.runOnce(),
    (err) => err instanceof SidecarError && err.fatal && err.code === "unauthorized",
  );
});

test("major version mismatch is fatal", async (t) => {
  const gateway = makeGateway();
  const gp = await listen(gateway.server);
  t.after(async () => {
    await closeServer(gateway.server);
  });
  gateway.state.serverVersion = "1.0.0";
  const sidecar = makeSidecar(gp, tempStatePath(t));
  await assert.rejects(
    () => sidecar.runOnce(),
    (err) => err instanceof SidecarError && err.fatal && err.code === "version_mismatch",
  );
});

test("retryable upstream failures are not cached for replay", async (t) => {
  const gateway = makeGateway();
  const provider = makeProvider();
  const gp = await listen(gateway.server);
  const pp = await listen(provider.server);
  t.after(async () => {
    await closeServer(gateway.server);
    await closeServer(provider.server);
  });
  const base = `http://127.0.0.1:${pp}`;
  const task = makeTask("task-fail", "checkin", base, { path: "/fail500" });
  gateway.state.tasks.push(task, { ...task });
  const statePath = tempStatePath(t);
  const sidecar = makeSidecar(gp, statePath);

  await sidecar.runOnce();
  assert.equal(provider.state.count, 1);
  assert.equal(gateway.state.results[0].body.ok, false);
  assert.equal(gateway.state.results[0].body.retryable, true);

  await sidecar.runOnce();
  assert.equal(provider.state.count, 2, "retryable failure is retried on replay");
  assert.equal(gateway.state.results[1].body.ok, false);
});
