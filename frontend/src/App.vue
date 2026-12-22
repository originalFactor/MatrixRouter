<script setup>
import { computed, onMounted } from "vue";
import { api } from "./api.js";
import { enumLabel, t } from "./i18n.js";
import {
  NAV_ITEMS,
  dismissToast,
  isAdmin,
  navigate,
  routeName,
  store,
} from "./store.js";
import LanguageSwitcher from "./components/LanguageSwitcher.vue";
import LoginView from "./views/LoginView.vue";
import InviteView from "./views/InviteView.vue";
import DashboardView from "./views/DashboardView.vue";
import UsersView from "./views/UsersView.vue";
import ProvidersView from "./views/ProvidersView.vue";
import RoutingView from "./views/RoutingView.vue";
import PricingView from "./views/PricingView.vue";
import RequestsView from "./views/RequestsView.vue";
import SessionsView from "./views/SessionsView.vue";
import SidecarView from "./views/SidecarView.vue";
import PluginsView from "./views/PluginsView.vue";
import AuditView from "./views/AuditView.vue";
import AccountView from "./views/AccountView.vue";

const VIEWS = {
  dashboard: DashboardView,
  users: UsersView,
  providers: ProvidersView,
  routing: RoutingView,
  pricing: PricingView,
  requests: RequestsView,
  sessions: SessionsView,
  sidecar: SidecarView,
  plugins: PluginsView,
  audit: AuditView,
  account: AccountView,
};

const route = computed(() => routeName());
const admin = computed(() => isAdmin());
const showInvite = computed(() => route.value === "invite");
const showLogin = computed(() => !store.user && !showInvite.value);
const effectiveRoute = computed(() => {
  if (!store.user) return "dashboard";
  if (!admin.value) return "account";
  return VIEWS[route.value] ? route.value : "dashboard";
});
const currentView = computed(() => VIEWS[effectiveRoute.value] || DashboardView);
const activeLabel = computed(() => {
  const item = NAV_ITEMS.find((i) => i.name === effectiveRoute.value);
  return item ? t(item.labelKey) : t("nav.dashboard");
});
const visibleNav = computed(() => NAV_ITEMS.filter((i) => (i.admin ? admin.value : true)));

function go(item) {
  navigate(item.name === "dashboard" ? "/admin/" : `/admin/${item.name}`);
}

function onLoggedIn(user) {
  store.user = user;
  navigate(isAdmin() ? "/admin/" : "/admin/account");
}

async function logout() {
  try {
    await api("/admin/api/auth/logout", { method: "POST" });
  } catch {
    // The local session is cleared regardless of the logout response.
  }
  store.user = null;
  navigate("/admin/login");
}

onMounted(async () => {
  try {
    const res = await api("/admin/api/auth/me");
    store.user = res.user;
  } catch {
    store.user = null;
  }
  store.ready = true;
  if (store.user) {
    if (route.value === "login" || route.value === "invite") {
      navigate(isAdmin() ? "/admin/" : "/admin/account");
    } else if (!isAdmin() && route.value !== "account") {
      navigate("/admin/account");
    }
  }
});
</script>

<template>
  <div v-if="!store.ready" class="loading">{{ t("app.loading") }}</div>
  <InviteView v-else-if="showInvite" />
  <LoginView v-else-if="showLogin" @logged-in="onLoggedIn" />
  <div v-else class="layout">
    <aside class="sidebar">
      <div class="brand"><span class="brand-mark">M</span><span>MatrixRouter</span></div>
      <nav class="nav">
        <button
          v-for="item in visibleNav"
          :key="item.name"
          :class="{ active: effectiveRoute === item.name }"
          type="button"
          @click="go(item)"
        >
          <span class="icon">{{ item.icon }}</span><span class="label">{{ t(item.labelKey) }}</span>
        </button>
      </nav>
      <div class="sidebar-foot">
        <div class="sidebar-user">
          <strong>{{ store.user.username }}</strong>
          <span class="badge neutral">{{ enumLabel("role", store.user.role) }}</span>
        </div>
        <button class="btn small" type="button" @click="logout">{{ t("app.signOut") }}</button>
      </div>
    </aside>
    <div class="main">
      <header class="topbar">
        <h1>{{ activeLabel }}</h1>
        <div class="topbar-right">
          <span>{{ t("app.signedInAs") }}</span>
          <strong>{{ store.user.username }}</strong>
          <LanguageSwitcher />
        </div>
      </header>
      <main class="content">
        <component :is="currentView" :key="effectiveRoute" />
      </main>
    </div>
  </div>
  <div class="toasts">
    <div
      v-for="t in store.toasts"
      :key="t.id"
      class="toast"
      :class="t.type"
      @click="dismissToast(t.id)"
    >
      {{ t.message }}
    </div>
  </div>
</template>
