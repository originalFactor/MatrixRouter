import { reactive } from "vue";
import { toast as sonnerToast } from "vue-sonner";

export interface User {
  id: string;
  username: string;
  role: string;
  status?: string;
  [key: string]: unknown;
}

export interface PluginNav {
  plugin_id: string;
  navLabel?: string;
  icon?: string;
  [key: string]: unknown;
}

export interface NavItem {
  name: string;
  labelKey: string;
  icon: string;
  admin: boolean;
  group: string;
  label?: string;
  path?: string;
}

export interface NavGroup {
  id: string;
  labelKey: string;
}

export interface StoreState {
  user: User | null;
  ready: boolean;
  path: string;
  query: URLSearchParams;
}

export type ToastType = "info" | "error" | "success";

export const store = reactive<StoreState>({
  user: null,
  ready: false,
  path: window.location.pathname,
  query: new URLSearchParams(window.location.search),
});

export function toast(message: string, type: ToastType = "info"): void {
  if (type === "error") sonnerToast.error(message);
  else if (type === "success") sonnerToast.success(message);
  else sonnerToast.info(message);
}

export function routeName(): string {
  const path = store.path.replace(/\/+$/, "");
  if (path === "") return "home";
  if (path.startsWith("/plugin/")) return "plugin-frame";
  return path.slice(1).split("/")[0] || "home";
}

export function pluginIdFromPath(): string {
  const path = store.path.replace(/\/+$/, "");
  const prefix = "/plugin/";
  if (!path.startsWith(prefix)) return "";
  return decodeURIComponent(path.slice(prefix.length).split("/")[0] || "");
}

export function navigate(path: string): void {
  if (window.location.pathname + window.location.search !== path) {
    window.history.pushState({}, "", path);
  }
  syncLocation();
}

export function syncLocation(): void {
  store.path = window.location.pathname;
  store.query = new URLSearchParams(window.location.search);
}

window.addEventListener("popstate", syncLocation);

export function isAdmin(): boolean {
  return store.user?.role === "admin";
}

export const PLUGIN_NAVS = reactive<PluginNav[]>([]);

export const NAV_ITEMS: NavItem[] = [
  { name: "dashboard", labelKey: "nav.dashboard", icon: "LayoutDashboard", admin: false, group: "user" },
  { name: "account", labelKey: "nav.account", icon: "UserCircle", admin: false, group: "user" },
  { name: "admin-dashboard", labelKey: "nav.adminDashboard", icon: "LayoutDashboard", admin: true, group: "admin" },
  { name: "users", labelKey: "nav.users", icon: "Users", admin: true, group: "admin" },
  { name: "providers", labelKey: "nav.providers", icon: "Server", admin: true, group: "admin" },
  { name: "provider-monitor", labelKey: "nav.providerMonitor", icon: "Activity", admin: true, group: "admin" },
  { name: "templates", labelKey: "nav.templates", icon: "Layers", admin: true, group: "admin" },
  { name: "routing", labelKey: "nav.routing", icon: "Route", admin: true, group: "admin" },
  { name: "pricing", labelKey: "nav.pricing", icon: "Tags", admin: true, group: "admin" },
  { name: "requests", labelKey: "nav.requests", icon: "ListChecks", admin: true, group: "admin" },
  { name: "sessions", labelKey: "nav.sessions", icon: "MessagesSquare", admin: true, group: "admin" },
  { name: "plugins", labelKey: "nav.plugins", icon: "Puzzle", admin: true, group: "admin" },
  { name: "settings", labelKey: "nav.settings", icon: "Settings", admin: true, group: "admin" },
  { name: "audit", labelKey: "nav.audit", icon: "ScrollText", admin: true, group: "admin" },
];

export const NAV_GROUPS: NavGroup[] = [
  { id: "user", labelKey: "nav.groupUser" },
  { id: "admin", labelKey: "nav.groupAdmin" },
];
