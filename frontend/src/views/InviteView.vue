<script setup lang="ts">
import { reactive, ref } from "vue";
import { CircleAlertIcon, Loader2Icon } from "@lucide/vue";
import { api } from "../api";
import { t } from "../i18n";
import { navigate, store, toast } from "../store";
import { Alert, AlertDescription } from "@/components/ui/alert";
import { Button } from "@/components/ui/button";
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from "@/components/ui/card";
import { Input } from "@/components/ui/input";
import { Label } from "@/components/ui/label";
import LanguageSwitcher from "../components/LanguageSwitcher.vue";

const token = store.query.get("token") || "";
const form = reactive({ password: "", confirm: "" });
const error = ref("");
const busy = ref(false);
const done = ref(false);

async function submit(): Promise<void> {
  error.value = "";
  if (!token) {
    error.value = t("invite.missingToken");
    return;
  }
  if (form.password.length < 8) {
    error.value = t("invite.passwordTooShort");
    return;
  }
  if (form.password !== form.confirm) {
    error.value = t("invite.passwordMismatch");
    return;
  }
  busy.value = true;
  try {
    await api("/api/auth/accept-invite", {
      method: "POST",
      body: { token, password: form.password },
    });
    done.value = true;
    toast(t("invite.successToast"), "success");
    window.setTimeout(() => navigate("/login"), 900);
  } catch (e: any) {
    error.value = e.message || t("invite.failed");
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
            <span
              class="grid size-8 place-items-center rounded-lg bg-gradient-to-br from-blue-500 to-violet-500 text-sm font-bold text-white shadow-sm"
            >
              M
            </span>
            <span class="font-semibold tracking-tight">MatrixRouter</span>
          </div>
          <LanguageSwitcher />
        </div>
        <div class="grid gap-1">
          <CardTitle class="text-xl">{{ t("invite.heading") }}</CardTitle>
          <CardDescription>{{ t("invite.subtitle") }}</CardDescription>
        </div>
      </CardHeader>
      <CardContent>
        <form v-if="!done" class="grid gap-4" @submit.prevent="submit">
          <div class="grid gap-2">
            <Label for="invite-password">{{ t("invite.passwordLabel") }}</Label>
            <Input
              id="invite-password"
              v-model="form.password"
              type="password"
              autocomplete="new-password"
              required
            />
          </div>
          <div class="grid gap-2">
            <Label for="invite-confirm">{{ t("invite.confirmLabel") }}</Label>
            <Input
              id="invite-confirm"
              v-model="form.confirm"
              type="password"
              autocomplete="new-password"
              required
            />
          </div>
          <Alert v-if="error" variant="destructive">
            <CircleAlertIcon />
            <AlertDescription>{{ error }}</AlertDescription>
          </Alert>
          <Button type="submit" class="w-full" :disabled="busy">
            <Loader2Icon v-if="busy" class="animate-spin" />
            {{ busy ? t("invite.activating") : t("invite.activate") }}
          </Button>
        </form>
        <div v-else class="py-6 text-center text-sm text-muted-foreground">
          {{ t("invite.redirecting") }}
        </div>
      </CardContent>
    </Card>
  </div>
</template>
