import { defineConfig } from "vite";
import vue from "@vitejs/plugin-vue";

export default defineConfig({
  base: "/admin/",
  plugins: [vue()],
  build: {
    outDir: "dist",
    assetsDir: "assets",
    sourcemap: false,
    target: "es2020",
  },
  server: {
    port: 5173,
    proxy: {
      "/admin/api": "http://127.0.0.1:8080",
      "/v1": "http://127.0.0.1:8080",
      "/internal": "http://127.0.0.1:8080",
    },
  },
});
