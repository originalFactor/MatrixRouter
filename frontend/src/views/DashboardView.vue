<script setup lang="ts">
import { computed, onMounted, onUnmounted, ref } from "vue";
import { CircleAlertIcon, RefreshCwIcon } from "@lucide/vue";
import { api, fmtClock, fmtMicros, fmtNumber } from "../api";
import type { StatsBucket, StatsSummary } from "../types/api";
import type { ChartSeries } from "../components/LineChart.vue";
import { t } from "../i18n";
import { toast } from "../store";
import { Alert, AlertDescription } from "@/components/ui/alert";
import { Button } from "@/components/ui/button";
import {
  Card,
  CardAction,
  CardContent,
  CardDescription,
  CardHeader,
  CardTitle,
} from "@/components/ui/card";
import { Skeleton } from "@/components/ui/skeleton";
import StatCard from "../components/StatCard.vue";
import LineChart from "../components/LineChart.vue";

const rangeHours = ref(24);
const summary = ref<StatsSummary | null>(null);
const buckets = ref<StatsBucket[]>([]);
const loading = ref(false);
const lastUpdated = ref<Date | null>(null);
const error = ref("");
let timer: number | null = null;

const rangeOptions: Array<{ hours: number; labelKey: string }> = [
  { hours: 24, labelKey: "dashboard.range24" },
  { hours: 6, labelKey: "dashboard.range6" },
  { hours: 1, labelKey: "dashboard.range1" },
];

const bucketMinutes = computed(() => (rangeHours.value <= 1 ? 1 : rangeHours.value <= 6 ? 5 : 15));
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
  t("dashboard.lastUpdated", {
    time: lastUpdated.value ? fmtClock(lastUpdated.value.getTime()) : "-",
  }),
);

const labels = computed(() => buckets.value.map((b) => fmtClock(new Date(b.start).getTime())));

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
  const s = summary.value;
  if (!s || !s.requests) return "-";
  return `${((Number(s.succeeded) / Number(s.requests)) * 100).toFixed(1)}%`;
});

const chartLoading = computed(() => loading.value && !buckets.value.length);

async function load() {
  loading.value = true;
  error.value = "";
  try {
    const [sum, ts] = await Promise.all([
      api<StatsSummary>(`/api/stats/summary?range_hours=${rangeHours.value}`),
      api<{ buckets?: StatsBucket[] }>(
        `/api/stats/timeseries?range_hours=${rangeHours.value}&bucket_minutes=${bucketMinutes.value}`,
      ),
    ]);
    summary.value = sum;
    buckets.value = ts.buckets || [];
    lastUpdated.value = new Date();
  } catch (e: any) {
    error.value = e.message || t("dashboard.loadError");
    toast(error.value, "error");
  } finally {
    loading.value = false;
  }
}

function selectRange(hours: number): void {
  rangeHours.value = hours;
  load();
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
        <CardTitle>{{ t("dashboard.trafficOverview") }}</CardTitle>
        <CardDescription>{{ subtitle }}</CardDescription>
        <CardAction>
          <div class="flex flex-wrap items-center justify-end gap-2">
            <Button
              v-for="opt in rangeOptions"
              :key="opt.hours"
              size="sm"
              :variant="rangeHours === opt.hours ? 'default' : 'outline'"
              @click="selectRange(opt.hours)"
            >
              {{ t(opt.labelKey) }}
            </Button>
            <Button variant="outline" size="sm" :disabled="loading" @click="load">
              <RefreshCwIcon :class="{ 'animate-spin': loading }" />
              {{ t("common.refresh") }}
            </Button>
          </div>
        </CardAction>
      </CardHeader>
      <CardContent class="grid gap-3">
        <div class="text-xs text-muted-foreground">{{ lastUpdatedText }}</div>
        <Alert v-if="error" variant="destructive">
          <CircleAlertIcon />
          <AlertDescription>{{ error }}</AlertDescription>
        </Alert>
      </CardContent>
    </Card>

    <div class="grid grid-cols-[repeat(auto-fit,minmax(180px,1fr))] gap-4">
      <StatCard
        :label="t('dashboard.requests')"
        :value="fmtNumber(summary?.requests)"
        :hint="t('dashboard.lastRange', { hours: rangeHours })"
      />
      <StatCard
        :label="t('dashboard.successRate')"
        :value="successRate"
        :hint="t('dashboard.succeeded', { count: fmtNumber(summary?.succeeded) })"
      />
      <StatCard
        :label="t('dashboard.failedCancelled')"
        :value="`${fmtNumber(summary?.failed)} / ${fmtNumber(summary?.cancelled)}`"
        :hint="t('dashboard.partial', { count: fmtNumber(summary?.partial) })"
      />
      <StatCard
        :label="t('dashboard.totalTokens')"
        :value="fmtNumber(summary?.total_tokens)"
        :hint="
          t('dashboard.promptCompletion', {
            prompt: fmtNumber(summary?.prompt_tokens),
            completion: fmtNumber(summary?.completion_tokens),
          })
        "
      />
      <StatCard
        :label="t('dashboard.revenue')"
        :value="fmtMicros(summary?.revenue_micros)"
        :hint="t('dashboard.settledBilling')"
      />
    </div>

    <div class="grid gap-6 lg:grid-cols-2">
      <Card>
        <CardHeader>
          <CardTitle>{{ t("dashboard.requestsOverTime") }}</CardTitle>
          <CardDescription>{{ t("dashboard.countPerBucket", { minutes: bucketMinutes }) }}</CardDescription>
        </CardHeader>
        <CardContent class="grid gap-3">
          <div class="flex flex-wrap gap-4 text-xs text-muted-foreground">
            <span v-for="s in requestSeries" :key="s.name" class="inline-flex items-center gap-1.5">
              <span class="size-2.5 rounded-sm" :style="{ background: s.color }"></span>{{ s.name }}
            </span>
          </div>
          <Skeleton v-if="chartLoading" class="h-[210px] w-full" />
          <LineChart
            v-else
            :labels="labels"
            :series="requestSeries"
            :format-value="fmtNumber"
            :format-axis="fmtNumber"
          />
        </CardContent>
      </Card>

      <Card>
        <CardHeader>
          <CardTitle>{{ t("dashboard.tokensOverTime") }}</CardTitle>
          <CardDescription>{{ t("dashboard.tokensPerBucket") }}</CardDescription>
        </CardHeader>
        <CardContent class="grid gap-3">
          <div class="flex flex-wrap gap-4 text-xs text-muted-foreground">
            <span v-for="s in tokenSeries" :key="s.name" class="inline-flex items-center gap-1.5">
              <span class="size-2.5 rounded-sm" :style="{ background: s.color }"></span>{{ s.name }}
            </span>
          </div>
          <Skeleton v-if="chartLoading" class="h-[210px] w-full" />
          <LineChart
            v-else
            :labels="labels"
            :series="tokenSeries"
            :format-value="fmtNumber"
            :format-axis="fmtNumber"
          />
        </CardContent>
      </Card>
    </div>

    <Card>
      <CardHeader>
        <CardTitle>{{ t("dashboard.revenueOverTime") }}</CardTitle>
        <CardDescription>{{ t("dashboard.microsNote") }}</CardDescription>
      </CardHeader>
      <CardContent class="grid gap-3">
        <div class="flex flex-wrap gap-4 text-xs text-muted-foreground">
          <span v-for="s in moneySeries" :key="s.name" class="inline-flex items-center gap-1.5">
            <span class="size-2.5 rounded-sm" :style="{ background: s.color }"></span>{{ s.name }}
          </span>
        </div>
        <Skeleton v-if="chartLoading" class="h-[210px] w-full" />
        <LineChart
          v-else
          :labels="labels"
          :series="moneySeries"
          :format-value="(v) => fmtMicros(v)"
          :format-axis="(v) => fmtNumber(Math.round(v))"
        />
      </CardContent>
    </Card>
  </div>
</template>
