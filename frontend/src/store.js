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
  const path = store.path.replace(/\/+$/, "");
  if (path === "") return "home";
  if (path.startsWith("/plugin/")) return "plugin-frame";
  return path.slice(1).split("/")[0] || "home";
}

export function pluginIdFromPath() {
  const path = store.path.replace(/\/+$/, "");
  const prefix = "/plugin/";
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
  { name: "dashboard", labelKey: "nav.dashboard", icon: "LayoutDashboard", admin: true, group: "user" },
  { name: "account", labelKey: "nav.account", icon: "UserCircle", admin: false, group: "user" },
  { name: "users", labelKey: "nav.users", icon: "Users", admin: true, group: "admin" },
  { name: "providers", labelKey: "nav.providers", icon: "Server", admin: true, group: "admin" },
  { name: "templates", labelKey: "nav.templates", icon: "Layers", admin: true, group: "admin" },
  { name: "routing", labelKey: "nav.routing", icon: "Route", admin: true, group: "admin" },
  { name: "pricing", labelKey: "nav.pricing", icon: "Tags", admin: true, group: "admin" },
  { name: "requests", labelKey: "nav.requests", icon: "ListChecks", admin: true, group: "admin" },
  { name: "sessions", labelKey: "nav.sessions", icon: "MessagesSquare", admin: true, group: "admin" },
  { name: "plugins", labelKey: "nav.plugins", icon: "Puzzle", admin: true, group: "admin" },
  { name: "audit", labelKey: "nav.audit", icon: "ScrollText", admin: true, group: "admin" },
];

export const NAV_GROUPS = [
  { id: "user", labelKey: "nav.groupUser" },
  { id: "admin", labelKey: "nav.groupAdmin" },
];
