<script setup lang="ts">
import { computed, defineAsyncComponent, onMounted, ref, type Component } from "vue";
import { Loader2Icon, MenuIcon } from "@lucide/vue";
import { ApiError, api } from "./api";
import type { PluginNav, User } from "./store";
import { t } from "./i18n";
import { NAV_ITEMS, PLUGIN_NAVS, isAdmin, navigate, pluginIdFromPath, routeName, store } from "./store";
import { theme } from "./lib/theme";
import { Button } from "@/components/ui/button";
import { Separator } from "@/components/ui/separator";
import { Sheet, SheetContent, SheetHeader, SheetTitle } from "@/components/ui/sheet";
import { Toaster } from "@/components/ui/sonner";
import LanguageSwitcher from "./components/LanguageSwitcher.vue";
import ConfirmDialog from "./components/ConfirmDialog.vue";
import SidebarNav from "./components/SidebarNav.vue";
import LoginView from "./views/LoginView.vue";
import RegisterView from "./views/RegisterView.vue";
import InviteView from "./views/InviteView.vue";
import HomeView from "./views/HomeView.vue";

const asyncView = (loader: () => Promise<Component>) => defineAsyncComponent(loader);

const VIEW_LOADERS: Record<string, () => Promise<Component>> = {
  dashboard: () => import("./views/DashboardView.vue"),
  "admin-dashboard": () => import("./views/AdminDashboardView.vue"),
  users: () => import("./views/UsersView.vue"),
  providers: () => import("./views/ProvidersView.vue"),
  "provider-monitor": () => import("./views/ProviderMonitorView.vue"),
  templates: () => import("./views/TemplatesView.vue"),
  routing: () => import("./views/RoutingView.vue"),
  pricing: () => import("./views/PricingView.vue"),
  requests: () => import("./views/RequestsView.vue"),
  sessions: () => import("./views/SessionsView.vue"),
  plugins: () => import("./views/PluginsView.vue"),
  settings: () => import("./views/SettingsView.vue"),
  audit: () => import("./views/AuditView.vue"),
  account: () => import("./views/AccountView.vue"),
  "plugin-frame": () => import("./views/PluginFrameView.vue"),
};

const VIEWS = Object.fromEntries(
  Object.entries(VIEW_LOADERS).map(([name, loader]) => [name, asyncView(loader)]),
);

const mobileNavOpen = ref(false);
const route = computed(() => routeName());
const admin = computed(() => isAdmin());
const showInvite = computed(() => route.value === "invite");
const showRegister = computed(() => !store.user && route.value === "register");
const showHome = computed(() => !store.user && route.value === "home");
const showLogin = computed(
  () => !store.user && !showInvite.value && !showRegister.value && !showHome.value,
);
const routeAllowed = (name: string): boolean =>
  Boolean(VIEWS[name]) && (NAV_ITEMS.find((i) => i.name === name)?.admin ? admin.value : true);
const effectiveRoute = computed(() => {
  if (!store.user) return "dashboard";
  if (route.value === "plugin-frame" && admin.value) return "plugin-frame";
  if (routeAllowed(route.value)) return route.value;
  return admin.value ? "admin-dashboard" : "dashboard";
});
const currentView = computed(() => VIEWS[effectiveRoute.value] || VIEWS.dashboard);
const activeLabel = computed(() => {
  if (effectiveRoute.value === "plugin-frame") {
    const p = PLUGIN_NAVS.find((f) => pluginIdFromPath() === f.plugin_id);
    return p?.navLabel || "Plugin";
  }
  const item = NAV_ITEMS.find((i) => i.name === effectiveRoute.value);
  return item ? t(item.labelKey) : t("nav.dashboard");
});

function go(item: { name: string; path?: string }): void {
  if (item.path) navigate(item.path);
  else navigate(item.name === "dashboard" ? "/dashboard" : `/${item.name}`);
}

function onMobileNavigate(item: { name: string; path?: string }): void {
  mobileNavOpen.value = false;
  go(item);
}

async function onLoggedIn(user: User): Promise<void> {
  store.user = user;
  await loadPluginFrontends();
  navigate(isAdmin() ? "/admin-dashboard" : "/dashboard");
}

async function logout() {
  mobileNavOpen.value = false;
  try {
    await api("/api/auth/logout", { method: "POST" });
  } catch {
    // The local session is cleared regardless of the logout response.
  }
  store.user = null;
  navigate("/login");
}

async function loadPluginFrontends() {
  if (!isAdmin()) {
    PLUGIN_NAVS.splice(0, PLUGIN_NAVS.length);
    return;
  }
  try {
    const res = await api<{ frontends?: PluginNav[] }>("/api/plugin-frontends");
    PLUGIN_NAVS.splice(0, PLUGIN_NAVS.length, ...(res.frontends || []));
  } catch {
    PLUGIN_NAVS.splice(0, PLUGIN_NAVS.length);
  }
}

onMounted(async () => {
  try {
    const res = await api<{ user: User }>("/api/auth/me");
    store.user = res.user;
  } catch (error) {
    if (error instanceof ApiError && (error.status === 401 || error.status === 403)) {
      store.user = null;
    } else {
      console.error("auth bootstrap failed", error);
    }
  }
  await loadPluginFrontends();
  store.ready = true;
  if (store.user) {
    if (route.value === "login" || route.value === "invite" || route.value === "register") {
      navigate(isAdmin() ? "/admin-dashboard" : "/dashboard");
    } else {
      const allowed = routeAllowed(route.value);
      const fallback = isAdmin() ? "admin-dashboard" : "dashboard";
      if (!allowed) navigate(`/${fallback}`);
    }
  }
});
</script>

<template>
  <div v-if="!store.ready" class="grid h-full place-items-center text-muted-foreground">
    <div class="flex items-center gap-2 text-sm">
      <Loader2Icon class="size-4 animate-spin" />
      {{ t("app.loading") }}
    </div>
  </div>
  <InviteView v-else-if="showInvite" />
  <RegisterView v-else-if="showRegister" @logged-in="onLoggedIn" />
  <HomeView v-else-if="showHome" />
  <LoginView v-else-if="showLogin" @logged-in="onLoggedIn" />
  <div v-else class="flex h-full overflow-hidden bg-muted/30">
    <aside class="hidden w-60 shrink-0 border-r border-sidebar-border bg-sidebar md:block">
      <SidebarNav :active="effectiveRoute" @navigate="go" @logout="logout" />
    </aside>

    <Sheet v-model:open="mobileNavOpen">
      <SheetContent side="left" class="w-72 p-0 sm:max-w-72" :show-close-button="false">
        <SheetHeader class="sr-only">
          <SheetTitle>MatrixRouter</SheetTitle>
        </SheetHeader>
        <SidebarNav :active="effectiveRoute" @navigate="onMobileNavigate" @logout="logout" />
      </SheetContent>
    </Sheet>

    <div class="flex min-w-0 flex-1 flex-col overflow-hidden">
      <header class="flex h-14 shrink-0 items-center justify-between gap-3 border-b bg-background px-4 md:px-6">
        <div class="flex min-w-0 items-center gap-2">
          <Button
            variant="ghost"
            size="icon"
            class="md:hidden"
            :aria-label="t('app.menu')"
            @click="mobileNavOpen = true"
          >
            <MenuIcon class="size-5" />
          </Button>
          <h1 class="truncate text-lg font-semibold tracking-tight">{{ activeLabel }}</h1>
        </div>
        <div class="flex items-center gap-1.5">
          <span class="hidden text-xs text-muted-foreground sm:inline">{{ t("app.signedInAs") }}</span>
          <span class="hidden text-sm font-medium sm:inline">{{ store.user?.username }}</span>
          <Separator orientation="vertical" class="mx-1 hidden h-5 sm:block" />
          <LanguageSwitcher />
        </div>
      </header>
      <main class="flex-1 overflow-y-auto p-4 md:p-6">
        <div class="mx-auto w-full max-w-[1440px]">
          <Suspense :key="effectiveRoute">
            <component :is="currentView" />
            <template #fallback>
              <div class="grid min-h-48 place-items-center text-muted-foreground">
                <Loader2Icon class="size-4 animate-spin" />
              </div>
            </template>
          </Suspense>
        </div>
      </main>
    </div>
  </div>
  <Toaster :theme="theme" position="bottom-right" rich-colors />
  <ConfirmDialog />
</template>
