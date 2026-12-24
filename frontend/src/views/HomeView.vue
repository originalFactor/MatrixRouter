<script setup lang="ts">
import { computed } from "vue";
import { ArrowRightIcon, BoxesIcon, GlobeIcon, ShieldCheckIcon, WalletIcon } from "@lucide/vue";
import { t } from "../i18n";
import { isAdmin, navigate, store } from "../store";
import { Button } from "@/components/ui/button";
import type { Component } from "vue";
import { Card, CardContent, CardHeader, CardTitle } from "@/components/ui/card";
import LanguageSwitcher from "../components/LanguageSwitcher.vue";

const features = computed<Array<{ icon: Component; title: string; body: string }>>(() => [
  {
    icon: GlobeIcon,
    title: t("home.feature.protocols.title"),
    body: t("home.feature.protocols.body"),
  },
  {
    icon: WalletIcon,
    title: t("home.feature.wallet.title"),
    body: t("home.feature.wallet.body"),
  },
  {
    icon: ShieldCheckIcon,
    title: t("home.feature.routing.title"),
    body: t("home.feature.routing.body"),
  },
]);

const endpoints = computed(() => [
  { path: "/v1/chat/completions", label: t("home.endpoints.chat") },
  { path: "/v1/responses", label: t("home.endpoints.responses") },
  { path: "/v1/messages", label: t("home.endpoints.messages") },
]);

function enterConsole() {
  if (!store.user) {
    navigate("/login");
    return;
  }
  navigate(isAdmin() ? "/dashboard" : "/account");
}
</script>

<template>
  <div class="min-h-full bg-background">
    <header class="border-b bg-background/90 backdrop-blur">
      <div class="mx-auto flex h-16 w-full max-w-6xl items-center justify-between px-4 sm:px-6">
        <div class="flex items-center gap-2.5">
          <img src="@assets/logo.svg" alt="MatrixRouter" class="size-9 rounded-lg shadow-sm" />
          <span class="font-semibold tracking-tight">{{ t("home.title") }}</span>
        </div>
        <div class="flex items-center gap-2">
          <LanguageSwitcher />
          <Button size="sm" @click="enterConsole">
            {{ store.user ? t("home.openConsole") : t("home.signIn") }}
            <ArrowRightIcon />
          </Button>
        </div>
      </div>
    </header>

    <main class="mx-auto grid w-full max-w-6xl gap-14 px-4 py-14 sm:px-6 sm:py-20">
      <section class="grid items-center gap-10 lg:grid-cols-[1.15fr_0.85fr]">
        <div class="grid gap-6">
          <div class="inline-flex w-fit items-center gap-2 rounded-full border bg-muted/50 px-3 py-1 text-xs font-medium text-muted-foreground">
            <BoxesIcon class="size-3.5" />
            {{ t("home.eyebrow") }}
          </div>
          <div class="grid gap-4">
            <h1 class="max-w-2xl text-4xl font-semibold tracking-tight sm:text-6xl">
              {{ t("home.headline") }}
            </h1>
            <p class="max-w-2xl text-base leading-7 text-muted-foreground sm:text-lg">
              {{ t("home.subtitle") }}
            </p>
          </div>
          <div class="flex flex-wrap gap-3">
            <Button size="lg" @click="enterConsole">
              {{ store.user ? t("home.openDashboard") : t("home.signIn") }}
              <ArrowRightIcon />
            </Button>
            <Button
              v-if="store.user"
              size="lg"
              variant="outline"
              @click="navigate('/account')"
            >
              {{ t("home.openAccount") }}
            </Button>
          </div>
        </div>

        <Card class="overflow-hidden border-primary/15 bg-gradient-to-br from-muted/70 to-background shadow-xl">
          <CardHeader>
            <CardTitle class="text-base">{{ t("home.endpoints.title") }}</CardTitle>
          </CardHeader>
          <CardContent class="grid gap-3">
            <div
              v-for="endpoint in endpoints"
              :key="endpoint.path"
              class="flex items-center justify-between gap-4 rounded-lg border bg-background/80 px-3.5 py-3"
            >
              <span class="font-mono text-xs sm:text-sm">{{ endpoint.path }}</span>
              <span class="text-right text-xs text-muted-foreground">{{ endpoint.label }}</span>
            </div>
          </CardContent>
        </Card>
      </section>

      <section class="grid gap-4 md:grid-cols-3">
        <Card v-for="feature in features" :key="feature.title">
          <CardHeader class="gap-3">
            <div class="grid size-10 place-items-center rounded-lg border bg-muted">
              <component :is="feature.icon" class="size-5" />
            </div>
            <CardTitle class="text-base">{{ feature.title }}</CardTitle>
          </CardHeader>
          <CardContent class="text-sm leading-6 text-muted-foreground">
            {{ feature.body }}
          </CardContent>
        </Card>
      </section>
    </main>

    <footer class="border-t py-6">
      <div class="mx-auto flex w-full max-w-6xl items-center justify-between gap-4 px-4 text-xs text-muted-foreground sm:px-6">
        <span>{{ t("home.footer") }}</span>
        <span>{{ t("home.title") }}</span>
      </div>
    </footer>
  </div>
</template>
