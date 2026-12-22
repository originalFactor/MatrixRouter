import { ref } from "vue";

import en from "./locales/en.js";
import zhCN from "./locales/zh-CN.js";

const STORAGE_KEY = "matrixrouter.locale";
const messages = { en, "zh-CN": zhCN };

export const LOCALE_OPTIONS = [
  { value: "en", label: "English" },
  { value: "zh-CN", label: "简体中文" },
];

function normalizeLocale(value) {
  const lower = String(value || "").toLowerCase();
  if (lower.startsWith("zh")) return "zh-CN";
  if (lower.startsWith("en")) return "en";
  return "";
}

function detectLocale() {
  if (typeof window !== "undefined") {
    try {
      const stored = normalizeLocale(window.localStorage.getItem(STORAGE_KEY));
      if (stored) return stored;
    } catch {
      // Local storage can be unavailable; fall back to browser language.
    }
  }
  if (typeof navigator !== "undefined") {
    const candidates = [navigator.language, ...(navigator.languages || [])];
    for (const candidate of candidates) {
      const normalized = normalizeLocale(candidate);
      if (normalized) return normalized;
    }
  }
  return "en";
}

export const locale = ref(detectLocale());

function lookup(key) {
  const table = messages[locale.value] || messages.en;
  return table[key] ?? messages.en[key];
}

export function t(key, params = null) {
  const text = lookup(key);
  if (text === undefined) return key;
  if (!params) return text;
  return String(text).replace(/\{(\w+)\}/g, (match, name) =>
    Object.prototype.hasOwnProperty.call(params, name) ? String(params[name]) : match,
  );
}

export function hasMessage(key) {
  return lookup(key) !== undefined;
}

export function enumLabel(prefix, value) {
  if (value === null || value === undefined || value === "") return "-";
  const key = `${prefix}.${String(value)}`;
  return hasMessage(key) ? t(key) : String(value);
}

export function yesNo(value) {
  return value ? t("common.yes") : t("common.no");
}

export function localeTag() {
  return locale.value === "zh-CN" ? "zh-CN" : "en-US";
}

function applyDocumentLocale() {
  if (typeof document === "undefined") return;
  document.documentElement.lang = locale.value;
  document.title = t("app.title");
}

export function setLocale(next) {
  const normalized = normalizeLocale(next);
  if (!normalized) return;
  locale.value = normalized;
  applyDocumentLocale();
  if (typeof window !== "undefined") {
    try {
      window.localStorage.setItem(STORAGE_KEY, normalized);
    } catch {
      // The locale still applies for the current session if storage is unavailable.
    }
  }
}

applyDocumentLocale();
