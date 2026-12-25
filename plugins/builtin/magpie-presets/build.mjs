import { build } from "../../../../magpie-autocompact/node_modules/esbuild/lib/main.js";
import { resolve } from "node:path";

await build({
  entryPoints: ["src/index.ts"],
  outfile: "index.js",
  bundle: true,
  format: "esm",
  platform: "neutral",
  target: "es2020",
  nodePaths: [resolve("../../../../magpie-autocompact/node_modules")],
  external: ["matrixrouter"],
  legalComments: "none",
  sourcemap: false,
});
