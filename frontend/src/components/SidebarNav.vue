<script setup lang="ts">
import { computed } from "vue";
import {
  ActivityIcon,
  LayoutDashboardIcon,
  LayersIcon,
  ListChecksIcon,
  LogOutIcon,
  MessagesSquareIcon,
  PuzzleIcon,
  RouteIcon,
  ScrollTextIcon,
  ServerIcon,
  SettingsIcon,
  TagsIcon,
  UserCircleIcon,
  UsersIcon,
} from "@lucide/vue";
import { Badge } from "@/components/ui/badge";
import { Button } from "@/components/ui/button";
import { cn } from "@/lib/utils";
import type { Component } from "vue";
import type { NavItem, PluginNav } from "@/store";
import { enumLabel, t } from "@/i18n";
import { NAV_GROUPS, NAV_ITEMS, PLUGIN_NAVS, isAdmin, store } from "@/store";

defineProps<{ active?: string }>();
defineEmits<{ navigate: [item: NavItem]; logout: [] }>();

const NAV_ICONS: Record<string, Component> = {
  Activity: ActivityIcon,
  LayoutDashboard: LayoutDashboardIcon,
  Users: UsersIcon,
  Server: ServerIcon,
  Layers: LayersIcon,
  Route: RouteIcon,
  Tags: TagsIcon,
  ListChecks: ListChecksIcon,
  MessagesSquare: MessagesSquareIcon,
  Puzzle: PuzzleIcon,
  Settings: SettingsIcon,
  ScrollText: ScrollTextIcon,
  UserCircle: UserCircleIcon,
};

const visibleGroups = computed(() =>
  NAV_GROUPS.map((group) => ({
    ...group,
    items: NAV_ITEMS.filter((item) => item.group === group.id && (item.admin ? isAdmin() : true)),
  })).filter((group) => group.items.length),
);

const pluginItems = computed<NavItem[]>(() =>
  PLUGIN_NAVS.filter(() => isAdmin()).map((item: PluginNav) => ({
    name: `plugin:${item.plugin_id}`,
    labelKey: "",
    label: item.navLabel,
    icon: item.icon || "Puzzle",
    group: "plugins",
    admin: true,
    path: `/plugin/${item.plugin_id}`,
  })),
);
</script>

<template>
  <div class="flex h-full flex-col">
    <div class="flex items-center gap-2.5 px-3 py-2 text-sidebar-foreground">
      <img src="@assets/logo.svg" alt="MatrixRouter" class="size-8 shrink-0 rounded-lg shadow-sm" />
      <span class="text-base font-semibold tracking-tight">MatrixRouter</span>
    </div>

    <nav class="mt-4 flex flex-1 flex-col gap-1 overflow-y-auto px-2">
      <div v-for="group in visibleGroups" :key="group.id" class="flex flex-col gap-1">
        <div class="mt-2 px-3 text-xs font-medium uppercase tracking-wide text-muted-foreground">
          {{ t(group.labelKey) }}
        </div>
        <Button
          v-for="item in group.items"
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
      </div>

      <div v-if="pluginItems.length" class="flex flex-col gap-1">
        <div class="mt-2 px-3 text-xs font-medium uppercase tracking-wide text-muted-foreground">
          {{ t("nav.groupPlugins") }}
        </div>
        <Button
          v-for="item in pluginItems"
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
      </div>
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
