import { build } from "./node_modules/esbuild/lib/main.js";

await build({
  entryPoints: ["src/index.ts"],
  outfile: "index.js",
  bundle: true,
  format: "esm",
  platform: "neutral",
  target: "es2020",
  external: ["matrixrouter"],
  legalComments: "none",
  sourcemap: false,
});
