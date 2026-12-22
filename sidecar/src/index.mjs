#!/usr/bin/env node
import { Sidecar, SIDECAR_VERSION } from "./sidecar.mjs";

const env = process.env;
const token = env.MATRIXROUTER_SIDECAR_TOKEN || env.MR_SIDECAR_TOKEN || "";
if (!token) {
  console.error(
    `matrixrouter-sidecar ${SIDECAR_VERSION}: MATRIXROUTER_SIDECAR_TOKEN is required`,
  );
  process.exit(2);
}

function intEnv(name, fallback) {
  const v = env[name];
  if (v === undefined || v === "") return fallback;
  const n = Number(v);
  return Number.isFinite(n) && n > 0 ? Math.floor(n) : fallback;
}

const sidecar = new Sidecar({
  gatewayUrl: env.MR_GATEWAY_URL || env.MATRIXROUTER_URL || "http://127.0.0.1:8080",
  token,
  statePath: env.MR_SIDECAR_STATE || "data/sidecar-state.json",
  workerId: env.MR_SIDECAR_WORKER_ID || undefined,
  pollMs: intEnv("MR_SIDECAR_POLL_MS", 1000),
  leaseSeconds: intEnv("MR_SIDECAR_LEASE_SECONDS", 60),
  maxQueue: intEnv("MR_SIDECAR_MAX_QUEUE", 256),
});

const stop = () => {
  sidecar.log("shutdown signal received");
  sidecar.stop();
};
process.on("SIGINT", stop);
process.on("SIGTERM", stop);

const once = env.MR_SIDECAR_ONCE === "1" || process.argv.includes("--once");
sidecar.log(`starting sidecar ${SIDECAR_VERSION} gateway=${sidecar.gatewayUrl} worker=${sidecar.workerId}`);
if (once) {
  const result = await sidecar.run({ once: true }).catch((err) => {
    console.error(`sidecar cycle failed: ${err?.message || err}`);
    process.exitCode = 1;
    return null;
  });
  if (sidecar.fatalError) {
    process.exitCode = 2;
  } else if (result) {
    console.log(JSON.stringify(result));
  }
} else {
  await sidecar.run();
  if (sidecar.fatalError) process.exitCode = 2;
}
