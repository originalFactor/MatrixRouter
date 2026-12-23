import { reactive } from "vue";
import { toast as sonnerToast } from "vue-sonner";

export const store = reactive({
  user: null,
  ready: false,
  path: window.location.pathname,
  query: new URLSearchParams(window.location.search),
});

export function toast(message, type = "info") {
  if (type === "error") sonnerToast.error(message);
  else if (type === "success") sonnerToast.success(message);
  else sonnerToast.info(message);
}

export function routeName() {
  const path = store.path.replace(/\/+$/, "") || "/admin";
  if (path === "/admin") return "dashboard";
  if (path.startsWith("/admin/plugin/")) return "plugin-frame";
  if (path.startsWith("/admin/")) return path.slice("/admin/".length).split("/")[0] || "dashboard";
  return "dashboard";
}

export function pluginIdFromPath() {
  const path = store.path.replace(/\/+$/, "");
  const prefix = "/admin/plugin/";
  if (!path.startsWith(prefix)) return "";
  return decodeURIComponent(path.slice(prefix.length).split("/")[0] || "");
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

export const PLUGIN_NAVS = reactive([]);

export const NAV_ITEMS = [
  { name: "dashboard", labelKey: "nav.dashboard", icon: "LayoutDashboard", admin: true },
  { name: "users", labelKey: "nav.users", icon: "Users", admin: true },
  { name: "providers", labelKey: "nav.providers", icon: "Server", admin: true },
  { name: "templates", labelKey: "nav.templates", icon: "Layers", admin: true },
  { name: "routing", labelKey: "nav.routing", icon: "Route", admin: true },
  { name: "pricing", labelKey: "nav.pricing", icon: "Tags", admin: true },
  { name: "requests", labelKey: "nav.requests", icon: "ListChecks", admin: true },
  { name: "sessions", labelKey: "nav.sessions", icon: "MessagesSquare", admin: true },
  { name: "plugins", labelKey: "nav.plugins", icon: "Puzzle", admin: true },
  { name: "audit", labelKey: "nav.audit", icon: "ScrollText", admin: true },
  { name: "account", labelKey: "nav.account", icon: "UserCircle", admin: false },
];
