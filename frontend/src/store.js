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
  { name: "dashboard", label: "Dashboard", icon: "▦", admin: true },
  { name: "users", label: "Users & Wallet", icon: "◉", admin: true },
  { name: "providers", label: "Providers & Keys", icon: "⚙", admin: true },
  { name: "routing", label: "Routing", icon: "⇄", admin: true },
  { name: "pricing", label: "Pricing", icon: "▤", admin: true },
  { name: "requests", label: "Requests", icon: "≡", admin: true },
  { name: "sessions", label: "Sessions", icon: "◫", admin: true },
  { name: "sidecar", label: "Sidecar", icon: "◈", admin: true },
  { name: "plugins", label: "Plugins", icon: "◆", admin: true },
  { name: "audit", label: "Audit & Config", icon: "✓", admin: true },
  { name: "account", label: "My Account", icon: "☺", admin: false },
];
