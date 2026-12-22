import { reactive } from "vue";

export const store = reactive({
  user: null,
  ready: false,
  path: window.location.pathname,
  query: new URLSearchParams(window.location.search),
  toasts: [],
});

let toastId = 0;

export function toast(message, type = "info") {
  const id = ++toastId;
  store.toasts.push({ id, message, type });
  window.setTimeout(() => dismissToast(id), 4500);
}

export function dismissToast(id) {
  const idx = store.toasts.findIndex((t) => t.id === id);
  if (idx >= 0) store.toasts.splice(idx, 1);
}

export function routeName() {
  const path = store.path.replace(/\/+$/, "") || "/admin";
  if (path === "/admin") return "dashboard";
  if (path.startsWith("/admin/")) return path.slice("/admin/".length).split("/")[0] || "dashboard";
  return "dashboard";
}

export function navigate(path) {
  if (window.location.pathname + window.location.search !== path) {
    window.history.pushState({}, "", path);
  }
  syncLocation();
}

export function syncLocation() {
  store.path = window.location.pathname;
  store.query = new URLSearchParams(window.location.search);
}

window.addEventListener("popstate", syncLocation);

export function isAdmin() {
  return store.user?.role === "admin";
}

export const NAV_ITEMS = [
  { name: "dashboard", labelKey: "nav.dashboard", icon: "▦", admin: true },
  { name: "users", labelKey: "nav.users", icon: "◉", admin: true },
  { name: "providers", labelKey: "nav.providers", icon: "⚙", admin: true },
  { name: "routing", labelKey: "nav.routing", icon: "⇄", admin: true },
  { name: "pricing", labelKey: "nav.pricing", icon: "▤", admin: true },
  { name: "requests", labelKey: "nav.requests", icon: "≡", admin: true },
  { name: "sessions", labelKey: "nav.sessions", icon: "◫", admin: true },
  { name: "sidecar", labelKey: "nav.sidecar", icon: "◈", admin: true },
  { name: "plugins", labelKey: "nav.plugins", icon: "◆", admin: true },
  { name: "audit", labelKey: "nav.audit", icon: "✓", admin: true },
  { name: "account", labelKey: "nav.account", icon: "☺", admin: false },
];
