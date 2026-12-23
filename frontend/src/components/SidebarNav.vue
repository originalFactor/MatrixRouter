<script setup>
import { computed } from "vue";
import {
  LayoutDashboardIcon,
  LayersIcon,
  ListChecksIcon,
  LogOutIcon,
  MessagesSquareIcon,
  PuzzleIcon,
  RouteIcon,
  ScrollTextIcon,
  ServerIcon,
  TagsIcon,
  UserCircleIcon,
  UsersIcon,
} from "@lucide/vue";
import { Badge } from "@/components/ui/badge";
import { Button } from "@/components/ui/button";
import { cn } from "@/lib/utils";
import { enumLabel, t } from "@/i18n.js";
import { NAV_ITEMS, PLUGIN_NAVS, isAdmin, store } from "@/store.js";

defineProps({
  active: { type: String, default: "" },
});
defineEmits(["navigate", "logout"]);

const NAV_ICONS = {
  LayoutDashboard: LayoutDashboardIcon,
  Users: UsersIcon,
  Server: ServerIcon,
  Layers: LayersIcon,
  Route: RouteIcon,
  Tags: TagsIcon,
  ListChecks: ListChecksIcon,
  MessagesSquare: MessagesSquareIcon,
  Puzzle: PuzzleIcon,
  ScrollText: ScrollTextIcon,
  UserCircle: UserCircleIcon,
};

const visibleNav = computed(() => {
  const base = NAV_ITEMS.filter((item) => (item.admin ? isAdmin() : true));
  const pluginItems = PLUGIN_NAVS.filter((item) => isAdmin()).map((item) => ({
    name: `plugin:${item.plugin_id}`,
    labelKey: "",
    label: item.navLabel,
    icon: item.icon || "Puzzle",
    admin: true,
    path: `/admin/plugin/${item.plugin_id}`,
  }));
  return [...base, ...pluginItems];
});
</script>

<template>
  <div class="flex h-full flex-col">
    <div class="flex items-center gap-2.5 px-3 py-2 text-sidebar-foreground">
      <span
        class="grid size-8 shrink-0 place-items-center rounded-lg bg-gradient-to-br from-blue-500 to-violet-500 text-sm font-bold text-white shadow-sm"
      >
        M
      </span>
      <span class="text-base font-semibold tracking-tight">MatrixRouter</span>
    </div>

    <nav class="mt-4 flex flex-1 flex-col gap-1 overflow-y-auto px-2">
      <Button
        v-for="item in visibleNav"
        :key="item.name"
        variant="ghost"
        :class="
          cn(
            'h-9 w-full justify-start gap-2.5 px-3 font-normal',
            active === item.name
              ? 'bg-sidebar-accent font-medium text-sidebar-accent-foreground'
              : 'text-sidebar-foreground/75 hover:bg-sidebar-accent/60 hover:text-sidebar-accent-foreground',
          )
        "
        @click="$emit('navigate', item)"
      >
        <component :is="NAV_ICONS[item.icon]" />
        <span class="truncate">{{ item.label || t(item.labelKey) }}</span>
      </Button>
    </nav>

    <div class="mt-4 border-t border-sidebar-border px-3 py-3">
      <div class="mb-3 flex items-center justify-between gap-2">
        <div class="min-w-0">
          <div class="truncate text-sm font-medium">{{ store.user?.username }}</div>
          <div class="truncate text-xs text-muted-foreground">{{ enumLabel("role", store.user?.role) }}</div>
        </div>
        <Badge variant="secondary">{{ enumLabel("role", store.user?.role) }}</Badge>
      </div>
      <Button variant="outline" size="sm" class="w-full justify-start gap-2" @click="$emit('logout')">
        <LogOutIcon />
        {{ t("app.signOut") }}
      </Button>
    </div>
  </div>
</template>
