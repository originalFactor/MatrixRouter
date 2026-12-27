<script setup lang="ts">
import { computed, onMounted, onUnmounted, ref } from "vue";
import { CircleAlertIcon, RefreshCwIcon } from "@lucide/vue";
import { api, fmtClock, fmtMicros, fmtNumber, fmtTime } from "../api";
import type { DashboardOverview, DashboardProviderKey, DashboardUserData, StatsBucket, StatsSummary } from "../types/api";
import type { ChartSeries } from "../components/LineChart.vue";
import { enumLabel, t } from "../i18n";
import { store, toast } from "../store";
import { Alert, AlertDescription } from "@/components/ui/alert";
import { Button } from "@/components/ui/button";
import { Card, CardAction, CardContent, CardDescription, CardHeader, CardTitle } from "@/components/ui/card";
import { Skeleton } from "@/components/ui/skeleton";
import StatCard from "../components/StatCard.vue";
import LineChart from "../components/LineChart.vue";

const props = defineProps<{ mode?: "user" | "admin" }>();
const isViteDev = import.meta.env.DEV;
const rangeHours = ref(24);
const overview = ref<DashboardOverview | null>(null);
const loading = ref(false);
const devRestarting = ref(false);
const lastUpdated = ref<Date | null>(null);
const error = ref("");
let timer: number | null = null;

const rangeOptions: Array<{ hours: number; labelKey: string }> = [
  { hours: 24, labelKey: "dashboard.range24" },
  { hours: 24 * 7, labelKey: "dashboard.range7d" },
  { hours: 24 * 30, labelKey: "dashboard.range30d" },
];
const selectedRangeLabel = computed(() => {
  const option = rangeOptions.find((item) => item.hours === rangeHours.value);
  return option ? t(option.labelKey) : "";
});
const bucketMinutes = computed(() => (rangeHours.value === 24 ? 30 : 24 * 60));
const bucketLabel = computed(() => t("dashboard.bucketLabel", { minutes: bucketMinutes.value }));
const timezone = computed(() => {
  try {
    return Intl.DateTimeFormat().resolvedOptions().timeZone || t("dashboard.localTime");
  } catch {
    return t("dashboard.localTime");
  }
});
const subtitle = computed(() =>
  t("dashboard.subtitle", { bucketLabel: bucketLabel.value, timezone: timezone.value }),
);
const lastUpdatedText = computed(() =>
  t("dashboard.lastUpdated", { time: lastUpdated.value ? fmtClock(lastUpdated.value.getTime()) : "-" }),
);
const isAdmin = computed(() => props.mode === "admin");
const summary = computed<StatsSummary | null>(() => overview.value?.summary || overview.value?.user?.summary || null);
const buckets = computed<StatsBucket[]>(() => overview.value?.buckets || []);
const labels = computed(() => buckets.value.map((bucket) => fmtClock(new Date(bucket.start).getTime())));
const requestSeries = computed<ChartSeries[]>(() => [
  { name: t("dashboard.series.succeeded"), color: "#2563eb", values: buckets.value.map((b) => b.succeeded) },
  { name: t("dashboard.series.failed"), color: "#dc2626", values: buckets.value.map((b) => b.failed) },
  { name: t("dashboard.series.cancelled"), color: "#d97706", values: buckets.value.map((b) => b.cancelled) },
  { name: t("dashboard.series.partial"), color: "#16a34a", values: buckets.value.map((b) => b.partial) },
]);
const tokenSeries = computed<ChartSeries[]>(() => [
  { name: t("dashboard.series.promptTokens"), color: "#2563eb", values: buckets.value.map((b) => b.prompt_tokens) },
  { name: t("dashboard.series.completionTokens"), color: "#16a34a", values: buckets.value.map((b) => b.completion_tokens) },
]);
const moneySeries = computed<ChartSeries[]>(() => [
  { name: t("dashboard.series.revenueMicros"), color: "#2563eb", values: buckets.value.map((b) => b.revenue_micros) },
]);
const successRate = computed(() => {
  const value = summary.value;
  if (!value || !value.requests) return "-";
  return `${((Number(value.succeeded) / Number(value.requests)) * 100).toFixed(1)}%`;
});
const chartLoading = computed(() => loading.value && !buckets.value.length);
const providerKeys = computed(() => overview.value?.provider_keys || []);
const counts = computed(() => overview.value?.counts || {});
const userData = computed<DashboardUserData | null>(() => {
  if (overview.value?.user) return overview.value.user;
  if (!store.user) return null;
  return { id: store.user.id, username: store.user.username, role: store.user.role, status: store.user.status };
});

function providerBuckets(key: DashboardProviderKey): StatsBucket[] {
  return key.buckets || key.history || [];
}
function providerLabels(key: DashboardProviderKey): string[] {
  return providerBuckets(key).map((bucket) => fmtClock(new Date(bucket.start).getTime()));
}
function providerSeries(key: DashboardProviderKey): ChartSeries[] {
  const values = providerBuckets(key);
  return [
    { name: t("dashboard.series.succeeded"), color: "#16a34a", values: values.map((bucket) => bucket.succeeded) },
    { name: t("dashboard.series.failed"), color: "#dc2626", values: values.map((bucket) => bucket.failed) },
  ];
}
function formatDate(value?: string | null): string {
  return fmtTime(value);
}
function providerRequests(key: DashboardProviderKey): number {
  return key.requests ?? key.total_requests ?? key.totals?.requests ?? (key.succeeded || 0) + (key.failed || 0);
}
function providerCheckinStatus(key: DashboardProviderKey): string {
  const value = key.checkin_status || key.tasks?.checkin?.status;
  return value ? enumLabel("status", value) : "-";
}
function providerSucceeded(key: DashboardProviderKey): number | undefined {
  return key.succeeded ?? key.totals?.succeeded;
}
function providerFailed(key: DashboardProviderKey): number | undefined {
  return key.failed ?? key.totals?.failed;
}

async function load() {
  loading.value = true;
  error.value = "";
  try {
    const scope = isAdmin.value ? "" : "&scope=user";
    overview.value = await api<DashboardOverview>(
      `/api/dashboard/overview?range_hours=${rangeHours.value}&bucket_minutes=${bucketMinutes.value}${scope}`,
    );
    lastUpdated.value = new Date();
  } catch (e: any) {
    error.value = e?.message || t("dashboard.loadError");
    toast(error.value, "error");
  } finally {
    loading.value = false;
  }
}
function selectRange(hours: number): void {
  rangeHours.value = hours;
  load();
}
async function requestDevRestart(): Promise<void> {
  devRestarting.value = true;
  try {
    await api("/api/dev/rebuild-restart", { method: "POST" });
    toast(t("dashboard.devRestartAccepted"), "success");
  } catch (e: any) {
    toast(e?.message || t("dashboard.devRestartFailed"), "error");
  } finally {
    devRestarting.value = false;
  }
}
onMounted(() => {
  load();
  timer = window.setInterval(load, 30000);
});
onUnmounted(() => {
  if (timer) window.clearInterval(timer);
});
</script>

<template>
  <div class="grid gap-6">
    <Card>
      <CardHeader>
        <CardTitle>{{ isAdmin ? t("dashboard.trafficOverview") : t("dashboard.myOverview") }}</CardTitle>
        <CardDescription>{{ subtitle }}</CardDescription>
        <CardAction>
          <div class="flex flex-wrap items-center justify-end gap-2">
            <Button v-for="opt in rangeOptions" :key="opt.hours" size="sm" :variant="rangeHours === opt.hours ? 'default' : 'outline'" @click="selectRange(opt.hours)">
              {{ t(opt.labelKey) }}
            </Button>
            <Button v-if="isAdmin && isViteDev" variant="outline" size="sm" :disabled="devRestarting" @click="requestDevRestart">
              <RefreshCwIcon :class="{ 'animate-spin': devRestarting }" />{{ devRestarting ? t("dashboard.devRestarting") : t("dashboard.devRestart") }}
            </Button>
            <Button variant="outline" size="sm" :disabled="loading" @click="load">
              <RefreshCwIcon :class="{ 'animate-spin': loading }" />{{ t("common.refresh") }}
            </Button>
          </div>
        </CardAction>
      </CardHeader>
      <CardContent class="grid gap-3">
        <div class="text-xs text-muted-foreground">{{ lastUpdatedText }}</div>
        <Alert v-if="error" variant="destructive"><CircleAlertIcon /><AlertDescription>{{ error }}</AlertDescription></Alert>
      </CardContent>
    </Card>

    <template v-if="isAdmin">
      <div class="grid grid-cols-[repeat(auto-fit,minmax(180px,1fr))] gap-4">
        <StatCard :label="t('dashboard.requests')" :value="fmtNumber(summary?.requests)" :hint="t('dashboard.lastRange', { range: selectedRangeLabel })" />
        <StatCard :label="t('dashboard.successRate')" :value="successRate" :hint="t('dashboard.succeeded', { count: fmtNumber(summary?.succeeded) })" />
        <StatCard :label="t('dashboard.failedCancelled')" :value="`${fmtNumber(summary?.failed)} / ${fmtNumber(summary?.cancelled)}`" :hint="t('dashboard.partial', { count: fmtNumber(summary?.partial) })" />
        <StatCard :label="t('dashboard.totalTokens')" :value="fmtNumber(summary?.total_tokens)" :hint="t('dashboard.promptCompletion', { prompt: fmtNumber(summary?.prompt_tokens), completion: fmtNumber(summary?.completion_tokens) })" />
        <StatCard :label="t('dashboard.revenue')" :value="fmtMicros(summary?.revenue_micros)" :hint="t('dashboard.settledBilling')" />
      </div>

      <div class="grid grid-cols-[repeat(auto-fit,minmax(180px,1fr))] gap-4">
        <StatCard :label="t('dashboard.users')" :value="fmtNumber(counts.users)" :hint="t('dashboard.activeUsers', { count: fmtNumber(counts.active_users) })" />
        <StatCard :label="t('dashboard.providerAccounts')" :value="fmtNumber(counts.provider_accounts)" :hint="t('dashboard.activeProviderAccounts', { count: fmtNumber(counts.active_provider_accounts) })" />
        <StatCard :label="t('dashboard.providerKeyCount')" :value="fmtNumber(counts.provider_keys)" :hint="t('dashboard.healthyProviderKeys', { count: fmtNumber(counts.healthy_provider_keys) })" />
        <StatCard :label="t('dashboard.walletTotal')" :value="fmtMicros(counts.total_wallet_balance_micros)" :hint="t('dashboard.walletTotalHint')" />
      </div>

      <div class="grid gap-6 lg:grid-cols-2">
        <Card><CardHeader><CardTitle>{{ t("dashboard.requestsOverTime") }}</CardTitle><CardDescription>{{ t("dashboard.countPerBucket", { minutes: bucketMinutes }) }}</CardDescription></CardHeader><CardContent class="grid gap-3"><div class="flex flex-wrap gap-4 text-xs text-muted-foreground"><span v-for="s in requestSeries" :key="s.name" class="inline-flex items-center gap-1.5"><span class="size-2.5 rounded-sm" :style="{ background: s.color }"></span>{{ s.name }}</span></div><Skeleton v-if="chartLoading" class="h-[210px] w-full" /><LineChart v-else :labels="labels" :series="requestSeries" :format-value="fmtNumber" :format-axis="fmtNumber" /></CardContent></Card>
        <Card><CardHeader><CardTitle>{{ t("dashboard.tokensOverTime") }}</CardTitle><CardDescription>{{ t("dashboard.tokensPerBucket") }}</CardDescription></CardHeader><CardContent class="grid gap-3"><div class="flex flex-wrap gap-4 text-xs text-muted-foreground"><span v-for="s in tokenSeries" :key="s.name" class="inline-flex items-center gap-1.5"><span class="size-2.5 rounded-sm" :style="{ background: s.color }"></span>{{ s.name }}</span></div><Skeleton v-if="chartLoading" class="h-[210px] w-full" /><LineChart v-else :labels="labels" :series="tokenSeries" :format-value="fmtNumber" :format-axis="fmtNumber" /></CardContent></Card>
      </div>
      <Card><CardHeader><CardTitle>{{ t("dashboard.revenueOverTime") }}</CardTitle><CardDescription>{{ t("dashboard.microsNote") }}</CardDescription></CardHeader><CardContent class="grid gap-3"><div class="flex flex-wrap gap-4 text-xs text-muted-foreground"><span v-for="s in moneySeries" :key="s.name" class="inline-flex items-center gap-1.5"><span class="size-2.5 rounded-sm" :style="{ background: s.color }"></span>{{ s.name }}</span></div><Skeleton v-if="chartLoading" class="h-[210px] w-full" /><LineChart v-else :labels="labels" :series="moneySeries" :format-value="(v) => fmtMicros(v)" :format-axis="(v) => fmtNumber(Math.round(v))" /></CardContent></Card>

      <Card>
        <CardHeader><CardTitle>{{ t("dashboard.providerKeys") }}</CardTitle><CardDescription>{{ t("dashboard.providerKeysDescription") }}</CardDescription></CardHeader>
        <CardContent><div v-if="!providerKeys.length" class="text-sm text-muted-foreground">{{ t("dashboard.noProviderKeys") }}</div><div v-else class="grid gap-4 md:grid-cols-2 xl:grid-cols-3">
          <Card v-for="key in providerKeys" :key="key.id" size="sm" class="min-w-0"><CardHeader class="gap-2"><div class="flex items-start justify-between gap-2"><div class="min-w-0"><CardTitle class="truncate text-base">{{ key.name || key.prefix || key.id }}</CardTitle><CardDescription class="truncate">{{ key.account_name || key.account || key.account_id || t("dashboard.unknownAccount") }}<span v-if="key.prefix"> · {{ key.prefix }}</span></CardDescription></div><span class="rounded-full border px-2 py-0.5 text-xs">{{ key.health || key.status || "-" }}</span></div></CardHeader><CardContent class="grid gap-3 text-sm"><LineChart :labels="providerLabels(key)" :series="providerSeries(key)" :format-value="fmtNumber" :format-axis="fmtNumber" /><div class="grid grid-cols-2 gap-x-3 gap-y-2 text-xs"><span class="text-muted-foreground">{{ t("dashboard.keyRequests") }}</span><span class="text-right tabular-nums">{{ fmtNumber(providerRequests(key)) }}</span><span class="text-muted-foreground">{{ t("dashboard.keySucceeded") }}</span><span class="text-right tabular-nums">{{ fmtNumber(providerSucceeded(key)) }}</span><span class="text-muted-foreground">{{ t("dashboard.keyFailed") }}</span><span class="text-right tabular-nums">{{ fmtNumber(providerFailed(key)) }}</span><span class="text-muted-foreground">{{ t("dashboard.balance") }}</span><span class="text-right tabular-nums">{{ fmtMicros(key.balance_micros, key.balance_currency || "USD") }}</span><span class="text-muted-foreground">{{ t("dashboard.lastBalance") }}</span><span class="text-right">{{ formatDate(key.last_balance_at) }}</span><span class="text-muted-foreground">{{ t("dashboard.checkin") }}</span><span class="text-right">{{ providerCheckinStatus(key) }}</span><span class="text-muted-foreground">{{ t("dashboard.checkinTime") }}</span><span class="text-right">{{ formatDate(key.last_checkin_at) }}</span><span class="text-muted-foreground">{{ t("dashboard.cooldown") }}</span><span class="text-right">{{ formatDate(key.cooldown_until) }}</span><span v-if="key.consecutive_failures || key.last_error || key.error" class="text-muted-foreground">{{ t("dashboard.keyError") }}</span><span v-if="key.consecutive_failures || key.last_error || key.error" class="text-right break-words">{{ key.consecutive_failures || 0 }} · {{ key.last_error || key.error || "-" }}</span></div></CardContent></Card>
        </div></CardContent>
      </Card>
    </template>

    <template v-else>
      <div class="grid grid-cols-[repeat(auto-fit,minmax(180px,1fr))] gap-4">
        <StatCard :label="t('dashboard.username')" :value="userData?.username || '-'" :hint="t('dashboard.roleStatus', { role: userData?.role || '-', status: userData?.status || '-' })" />
        <StatCard :label="t('dashboard.walletBalance')" :value="fmtMicros(userData?.wallet?.balance_micros, userData?.wallet?.currency || 'USD')" :hint="t('dashboard.currentBalance')" />
        <StatCard :label="t('dashboard.activeKeys')" :value="fmtNumber(userData?.api_keys?.filter((key) => key.status === 'active').length || 0)" :hint="t('dashboard.activeKeysHint')" />
        <StatCard :label="t('dashboard.requests')" :value="fmtNumber(summary?.requests)" :hint="t('dashboard.lastRange', { range: selectedRangeLabel })" />
        <StatCard :label="t('dashboard.totalTokens')" :value="fmtNumber(summary?.total_tokens)" :hint="t('dashboard.promptCompletion', { prompt: fmtNumber(summary?.prompt_tokens), completion: fmtNumber(summary?.completion_tokens) })" />
        <StatCard :label="t('dashboard.spending')" :value="fmtMicros(summary?.revenue_micros)" :hint="t('dashboard.currentSpending')" />
      </div>
      <Card><CardHeader><CardTitle>{{ t("dashboard.myActivity") }}</CardTitle><CardDescription>{{ t("dashboard.myActivityDescription") }}</CardDescription></CardHeader><CardContent><Skeleton v-if="chartLoading" class="h-[210px] w-full" /><LineChart v-else :labels="labels" :series="requestSeries" :format-value="fmtNumber" :format-axis="fmtNumber" /></CardContent></Card>
    </template>
  </div>
</template>
