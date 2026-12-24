<script setup lang="ts">
import { reactive, ref } from "vue";
import { CircleAlertIcon, Loader2Icon } from "@lucide/vue";
import { api } from "../api";
import type { User } from "../store";
import { t } from "../i18n";
import { Alert, AlertDescription } from "@/components/ui/alert";
import { Button } from "@/components/ui/button";
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from "@/components/ui/card";
import { Input } from "@/components/ui/input";
import { Label } from "@/components/ui/label";
import LanguageSwitcher from "../components/LanguageSwitcher.vue";

const emit = defineEmits<{ "logged-in": [user: User] }>();
const form = reactive({ username: "", password: "" });
const error = ref("");
const busy = ref(false);

async function submit(): Promise<void> {
  error.value = "";
  busy.value = true;
  try {
    const res = await api<{ user: User }>("/api/auth/login", {
      method: "POST",
      body: { username: form.username.trim(), password: form.password },
    });
    emit("logged-in", res.user);
  } catch (e: any) {
    error.value = e.message || t("login.failed");
  } finally {
    busy.value = false;
  }
}
</script>

<template>
  <div class="grid min-h-full place-items-center p-4 sm:p-6">
    <Card class="w-full max-w-sm gap-5 shadow-lg">
      <CardHeader class="gap-4">
        <div class="flex items-center justify-between gap-2">
          <div class="flex items-center gap-2.5">
            <img src="@assets/logo.svg" alt="MatrixRouter" class="size-8 shrink-0 rounded-lg shadow-sm" />
            <span class="font-semibold tracking-tight">MatrixRouter</span>
          </div>
          <LanguageSwitcher />
        </div>
        <div class="grid gap-1">
          <CardTitle class="text-xl">{{ t("login.heading") }}</CardTitle>
          <CardDescription>{{ t("login.subtitle") }}</CardDescription>
        </div>
      </CardHeader>
      <CardContent class="grid gap-4">
        <form class="grid gap-4" @submit.prevent="submit">
          <div class="grid gap-2">
            <Label for="login-username">{{ t("login.username") }}</Label>
            <Input
              id="login-username"
              v-model="form.username"
              autocomplete="username"
              required
            />
          </div>
          <div class="grid gap-2">
            <Label for="login-password">{{ t("login.password") }}</Label>
            <Input
              id="login-password"
              v-model="form.password"
              type="password"
              autocomplete="current-password"
              required
            />
          </div>
          <Alert v-if="error" variant="destructive">
            <CircleAlertIcon />
            <AlertDescription>{{ error }}</AlertDescription>
          </Alert>
          <Button type="submit" class="w-full" :disabled="busy">
            <Loader2Icon v-if="busy" class="animate-spin" />
            {{ busy ? t("login.signingIn") : t("login.signIn") }}
          </Button>
        </form>
        <p class="text-xs text-muted-foreground">{{ t("login.inviteHint") }}</p>
      </CardContent>
    </Card>
  </div>
</template>
