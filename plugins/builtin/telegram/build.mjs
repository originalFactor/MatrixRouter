import { build } from "./node_modules/esbuild/lib/main.js";
import { existsSync, readFileSync, statSync, writeFileSync } from "node:fs";
import { performance } from "node:perf_hooks";

const requiredPackage = new URL("./node_modules/teleproto/package.json", import.meta.url);
if (!existsSync(requiredPackage)) {
  throw new Error("Teleproto is not installed. Run npm ci in plugins/builtin/telegram before building.");
}

const started = performance.now();
await build({
  entryPoints: ["src/index.js"],
  outfile: "index.js",
  bundle: true,
  format: "esm",
  platform: "neutral",
  target: "es2020",
  mainFields: ["browser", "module", "main"],
  packages: "bundle",
  external: ["matrixrouter"],
  legalComments: "none",
  sourcemap: false,
  treeShaking: true,
  plugins: [{
    name: "matrixrouter-teleproto-platform",
    setup(pluginBuild) {
      pluginBuild.onLoad({ filter: /[\\/]teleproto[\\/]platform[\\/]crypto[\\/]index\.js$/ }, () => ({
        contents: readFileSync(new URL("./src/teleproto-crypto.js", import.meta.url), "utf8"),
        loader: "js"
      }));
      pluginBuild.onLoad({ filter: /[\\/]teleproto[\\/]platform[\\/]compression[\\/]index\.js$/ }, () => ({
        contents: readFileSync(new URL("./src/teleproto-compression.js", import.meta.url), "utf8"),
        loader: "js"
      }));
    }
  }, {
    name: "remove-node-only-teleproto-dependencies",
    setup(pluginBuild) {
      for (const name of ["socks", "mime", "node-localstorage"]) {
        pluginBuild.onResolve({ filter: new RegExp(`^${name.replace("-", "\\-")}$`) }, () => ({
          path: `${name}-unavailable-shim`,
          namespace: "teleproto-node-dependency"
        }));
      }
      pluginBuild.onLoad({ filter: /.*/, namespace: "teleproto-node-dependency" }, ({ path }) => ({
        contents: `export default undefined; export const createConnection = () => { throw new Error(${JSON.stringify(`${path} is unavailable in QuickJS`)}); };`,
        loader: "js"
      }));
    }
  }]
});
const bundlePath = "index.js";
writeFileSync(bundlePath, readFileSync(bundlePath, "utf8").replace(/[ \t]+(?=\r?$)/gm, ""));
const elapsedMs = performance.now() - started;
const bytes = statSync(bundlePath).size;
console.log(JSON.stringify({ bundle: bundlePath, bytes, buildMs: Math.round(elapsedMs) }));
