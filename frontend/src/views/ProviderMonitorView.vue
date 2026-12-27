<script setup lang="ts">
import { computed, onMounted, onUnmounted, ref } from "vue";
import { CalendarCheckIcon, CircleAlertIcon, Loader2Icon, RefreshCwIcon, WalletCardsIcon } from "@lucide/vue";
import { api, fmtMicros, fmtNumber, fmtTime } from "../api";
import type { DashboardOverview, DashboardProviderKey, ProviderAccount, StatsBucket } from "../types/api";
import { enumLabel, t } from "../i18n";
import { toast } from "../store";
import { Alert, AlertDescription } from "@/components/ui/alert";
import { Badge } from "@/components/ui/badge";
import { Button } from "@/components/ui/button";
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from "@/components/ui/card";
import LineChart from "../components/LineChart.vue";
import type { ChartSeries } from "../components/LineChart.vue";

const accounts = ref<ProviderAccount[]>([]);
const providerKeys = ref<DashboardProviderKey[]>([]);
const loading = ref(false);
const error = ref("");
const lastUpdated = ref<Date | null>(null);
const actionBusy = ref<Record<string, string>>({});
const actionTaskIds = ref<Record<string, string>>({});
let pollTimer: number | undefined;
let disposed = false;

type MonitorAccount = Omit<ProviderAccount, "keys"> & {
  keys: DashboardProviderKey[];
  last_balance_at?: string | null;
};

const monitorAccounts = computed<MonitorAccount[]>(() =>
  accounts.value.map((account) => ({
    ...account,
    keys: providerKeys.value.filter((key) => key.account_id === account.id),
  })),
);

function accountBuckets(account: MonitorAccount): StatsBucket[] {
  const buckets = account.keys.flatMap((key) => key.buckets || []);
  const grouped = new Map<string, StatsBucket>();
  for (const bucket of buckets) {
    const current = grouped.get(bucket.start) || {
      start: bucket.start,
      succeeded: 0,
      failed: 0,
      cancelled: 0,
      partial: 0,
      prompt_tokens: 0,
      completion_tokens: 0,
      revenue_micros: 0,
    };
    current.succeeded += bucket.succeeded || 0;
    current.failed += bucket.failed || 0;
    grouped.set(bucket.start, current);
  }
  return [...grouped.values()].sort((a, b) => a.start.localeCompare(b.start));
}

function accountSeries(account: MonitorAccount): ChartSeries[] {
  const buckets = accountBuckets(account);
  return [
    { name: t("dashboard.series.succeeded"), color: "#22c55e", values: buckets.map((bucket) => bucket.succeeded) },
    { name: t("dashboard.series.failed"), color: "#ef4444", values: buckets.map((bucket) => bucket.failed) },
  ];
}

function requestCount(account: MonitorAccount): number {
  return account.keys.reduce((total, key) => total + (key.requests || 0), 0);
}
function healthyKeyCount(account: MonitorAccount): number {
  return account.keys.filter((key) => key.health === "healthy").length;
}
function latestKey(account: MonitorAccount): DashboardProviderKey | undefined {
  return account.keys.find((key) => key.balance_micros !== null && key.balance_micros !== undefined) || account.keys[0];
}
function latestCheckin(account: MonitorAccount): string | null | undefined {
  return account.last_checkin_at || latestKey(account)?.last_checkin_at;
}
function statusLabel(account: MonitorAccount): string {
  return enumLabel("status", account.status);
}
function actionKey(accountId: string, type: "balance" | "checkin"): string {
  return `${accountId}:${type}`;
}
function isBusy(accountId: string, type: "balance" | "checkin"): boolean {
  return actionBusy.value[actionKey(accountId, type)] === "running";
}

async function load(): Promise<void> {
  loading.value = true;
  error.value = "";
  try {
    const [accountResponse, overview] = await Promise.all([
      api<{ accounts?: ProviderAccount[] }>("/api/provider-accounts"),
      api<DashboardOverview>("/api/dashboard/overview?range_hours=24&bucket_minutes=30&include_provider_keys=1"),
    ]);
    accounts.value = accountResponse.accounts || [];
    providerKeys.value = overview.provider_keys || [];
    lastUpdated.value = new Date();
  } catch (e: any) {
    error.value = e?.message || t("providerMonitor.loadError");
    toast(error.value, "error");
  } finally {
    loading.value = false;
  }
}

async function pollTask(account: MonitorAccount, type: "balance" | "checkin", taskId: string): Promise<void> {
  const key = actionKey(account.id, type);
  if (disposed || actionTaskIds.value[key] !== taskId) return;
  try {
    const task = await api<{ status: string; last_error?: string | null }>(
      `/api/plugin-tasks/${encodeURIComponent(taskId)}`,
    );
    if (["completed", "failed", "cancelled"].includes(task.status)) {
      const nextIds = { ...actionTaskIds.value };
      delete nextIds[key];
      actionTaskIds.value = nextIds;
      const nextBusy = { ...actionBusy.value };
      delete nextBusy[key];
      actionBusy.value = nextBusy;
      if (task.status === "completed") {
        await load();
      } else {
        toast(task.last_error || t("providerMonitor.taskFailed"), "error");
      }
      return;
    }
    pollTimer = window.setTimeout(() => void pollTask(account, type, taskId), 500);
  } catch (e: any) {
    const nextBusy = { ...actionBusy.value };
    delete nextBusy[key];
    actionBusy.value = nextBusy;
    toast(e?.message || t("providerMonitor.taskFailed"), "error");
  }
}

async function runTask(account: MonitorAccount, type: "balance" | "checkin"): Promise<void> {
  const key = actionKey(account.id, type);
  if (isBusy(account.id, type)) return;
  actionBusy.value = { ...actionBusy.value, [key]: "running" };
  try {
    const result = await api<{ task_id: string }>(`/api/provider-accounts/${encodeURIComponent(account.id)}/tasks`, {
      method: "POST",
      body: { type },
    });
    actionTaskIds.value = { ...actionTaskIds.value, [key]: result.task_id };
    toast(t("providerMonitor.taskEnqueued", { type: enumLabel("taskType", type), id: result.task_id.slice(0, 8) }), "success");
    void pollTask(account, type, result.task_id);
  } catch (e: any) {
    toast(e?.message || t("providerMonitor.taskFailed"), "error");
    const next = { ...actionBusy.value };
    delete next[key];
    actionBusy.value = next;
  }
}

onMounted(load);
onUnmounted(() => {
  disposed = true;
  if (pollTimer !== undefined) window.clearTimeout(pollTimer);
});
</script>

<template>
  <div class="grid gap-6">
    <Card class="border-primary/20 bg-gradient-to-br from-card via-card to-primary/5">
      <CardHeader class="gap-4 sm:flex-row sm:items-center sm:justify-between">
        <div>
          <CardTitle class="text-xl">{{ t("providerMonitor.title") }}</CardTitle>
          <CardDescription>{{ t("providerMonitor.subtitle") }}</CardDescription>
        </div>
        <Button variant="outline" :disabled="loading" @click="load">
          <RefreshCwIcon :class="{ 'animate-spin': loading }" />
          {{ t("common.refresh") }}
        </Button>
      </CardHeader>
      <CardContent class="flex flex-wrap items-center gap-x-6 gap-y-2 text-xs text-muted-foreground">
        <span>{{ t("providerMonitor.accountCount", { count: fmtNumber(accounts.length) }) }}</span>
        <span>{{ t("providerMonitor.lastUpdated", { time: lastUpdated ? fmtTime(lastUpdated.toISOString()) : "-" }) }}</span>
      </CardContent>
    </Card>

    <Alert v-if="error" variant="destructive"><CircleAlertIcon /><AlertDescription>{{ error }}</AlertDescription></Alert>
    <div v-if="!loading && !monitorAccounts.length" class="rounded-xl border border-dashed p-12 text-center text-sm text-muted-foreground">
      {{ t("providerMonitor.empty") }}
    </div>
    <div v-else class="grid gap-5 xl:grid-cols-2">
      <Card v-for="account in monitorAccounts" :key="account.id" class="min-w-0 overflow-visible">
        <CardHeader class="gap-4 border-b bg-muted/20 pb-5">
          <div class="flex flex-wrap items-start justify-between gap-3">
            <div class="min-w-0">
              <CardTitle class="truncate text-lg">{{ account.name }}</CardTitle>
              <CardDescription class="mt-1 truncate">{{ account.endpoint || account.base_urls?.[0] || t("dashboard.unknownAccount") }}</CardDescription>
            </div>
            <Badge :variant="account.status === 'active' ? 'secondary' : 'outline'">{{ statusLabel(account) }}</Badge>
          </div>
          <div class="grid gap-3 sm:grid-cols-3">
            <div class="rounded-lg border bg-background/70 p-3">
              <div class="text-xs text-muted-foreground">{{ t("dashboard.balance") }}</div>
              <div class="mt-1 text-lg font-semibold tabular-nums">{{ fmtMicros(account.balance_micros, account.balance_currency || "USD") }}</div>
              <div class="mt-1 text-xs text-muted-foreground">{{ fmtTime(account.last_balance_at) }}</div>
            </div>
            <div class="rounded-lg border bg-background/70 p-3">
              <div class="text-xs text-muted-foreground">{{ t("dashboard.checkin") }}</div>
              <div class="mt-1 text-lg font-semibold">{{ latestCheckin(account) ? t("providerMonitor.completed") : t("providerMonitor.notAvailable") }}</div>
              <div class="mt-1 text-xs text-muted-foreground">{{ fmtTime(latestCheckin(account)) }}</div>
            </div>
            <div class="rounded-lg border bg-background/70 p-3">
              <div class="text-xs text-muted-foreground">{{ t("providerMonitor.keys") }}</div>
              <div class="mt-1 text-lg font-semibold tabular-nums">{{ healthyKeyCount(account) }} / {{ account.keys.length }}</div>
              <div class="mt-1 text-xs text-muted-foreground">{{ fmtNumber(requestCount(account)) }} {{ t("dashboard.keyRequests") }}</div>
            </div>
          </div>
        </CardHeader>
        <CardContent class="grid gap-5 pt-5">
          <div v-if="accountBuckets(account).length" class="rounded-lg border bg-background/40 p-3">
            <div class="mb-3 flex items-center justify-between text-xs text-muted-foreground">
              <span>{{ t("providerMonitor.requestTrend") }}</span>
              <span>{{ t("providerMonitor.keyCount", { count: account.keys.length }) }}</span>
            </div>
            <LineChart :labels="accountBuckets(account).map((bucket) => new Date(bucket.start).toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' }))" :series="accountSeries(account)" :format-value="fmtNumber" :format-axis="fmtNumber" />
          </div>
          <div class="flex flex-wrap gap-2">
            <Button :disabled="isBusy(account.id, 'balance')" @click="runTask(account, 'balance')">
              <Loader2Icon v-if="isBusy(account.id, 'balance')" class="animate-spin" />
              <WalletCardsIcon v-else />
              {{ t("providerMonitor.fetchBalance") }}
            </Button>
            <Button variant="outline" :disabled="isBusy(account.id, 'checkin')" @click="runTask(account, 'checkin')">
              <Loader2Icon v-if="isBusy(account.id, 'checkin')" class="animate-spin" />
              <CalendarCheckIcon v-else />
              {{ t("providerMonitor.runCheckin") }}
            </Button>
          </div>
          <div v-if="account.keys.length" class="grid gap-2 border-t pt-4 text-xs">
            <div v-for="key in account.keys" :key="key.id" class="flex flex-wrap items-center justify-between gap-2">
              <span class="min-w-0 truncate text-muted-foreground">{{ key.name || key.prefix || key.id }}</span>
              <span :class="key.health === 'healthy' ? 'text-emerald-500' : 'text-destructive'">{{ key.health || key.status || "-" }}</span>
            </div>
          </div>
        </CardContent>
      </Card>
    </div>
  </div>
</template>
