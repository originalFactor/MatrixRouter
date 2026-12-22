<script setup>
import { computed, onMounted, onUnmounted, ref } from "vue";
import { api, fmtClock, fmtMicros, fmtNumber } from "../api.js";
import { t } from "../i18n.js";
import { toast } from "../store.js";
import LineChart from "../components/LineChart.vue";

const rangeHours = ref(24);
const summary = ref(null);
const buckets = ref([]);
const loading = ref(false);
const lastUpdated = ref(null);
const error = ref("");
let timer = null;

const rangeOptions = [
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

const requestSeries = computed(() => [
  { name: t("dashboard.series.succeeded"), color: "#2563eb", values: buckets.value.map((b) => b.succeeded) },
  { name: t("dashboard.series.failed"), color: "#dc2626", values: buckets.value.map((b) => b.failed) },
  { name: t("dashboard.series.cancelled"), color: "#d97706", values: buckets.value.map((b) => b.cancelled) },
  { name: t("dashboard.series.partial"), color: "#16a34a", values: buckets.value.map((b) => b.partial) },
]);

const tokenSeries = computed(() => [
  { name: t("dashboard.series.promptTokens"), color: "#2563eb", values: buckets.value.map((b) => b.prompt_tokens) },
  { name: t("dashboard.series.completionTokens"), color: "#16a34a", values: buckets.value.map((b) => b.completion_tokens) },
]);

const moneySeries = computed(() => [
  { name: t("dashboard.series.revenueMicros"), color: "#2563eb", values: buckets.value.map((b) => b.revenue_micros) },
  { name: t("dashboard.series.providerCostMicros"), color: "#d97706", values: buckets.value.map((b) => b.provider_cost_micros) },
]);

const successRate = computed(() => {
  const s = summary.value;
  if (!s || !s.requests) return "-";
  return `${((Number(s.succeeded) / Number(s.requests)) * 100).toFixed(1)}%`;
});

const marginMicros = computed(() => {
  const s = summary.value;
  if (!s) return 0;
  return Number(s.revenue_micros || 0) - Number(s.provider_cost_micros || 0);
});

async function load() {
  loading.value = true;
  error.value = "";
  try {
    const [sum, ts] = await Promise.all([
      api(`/admin/api/stats/summary?range_hours=${rangeHours.value}`),
      api(`/admin/api/stats/timeseries?range_hours=${rangeHours.value}&bucket_minutes=${bucketMinutes.value}`),
    ]);
    summary.value = sum;
    buckets.value = ts.buckets || [];
    lastUpdated.value = new Date();
  } catch (e) {
    error.value = e.message || t("dashboard.loadError");
    toast(error.value, "error");
  } finally {
    loading.value = false;
  }
}

function selectRange(hours) {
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
  <div class="grid">
    <div class="card">
      <div class="card-head">
        <div>
          <h2>{{ t("dashboard.trafficOverview") }}</h2>
          <div class="card-sub">{{ subtitle }}</div>
        </div>
        <div class="btn-row">
          <button
            v-for="opt in rangeOptions"
            :key="opt.hours"
            class="btn small"
            :class="{ primary: rangeHours === opt.hours }"
            @click="selectRange(opt.hours)"
          >
            {{ t(opt.labelKey) }}
          </button>
          <button class="btn small" :disabled="loading" @click="load">{{ t("common.refresh") }}</button>
        </div>
      </div>
      <div class="muted small">
        {{ lastUpdatedText }}
      </div>
      <div v-if="error" class="error-box" style="margin-top: 10px">{{ error }}</div>
    </div>

    <div class="grid stats">
      <div class="stat">
        <div class="label">{{ t("dashboard.requests") }}</div>
        <div class="value">{{ fmtNumber(summary?.requests) }}</div>
        <div class="hint">{{ t("dashboard.lastRange", { hours: rangeHours }) }}</div>
      </div>
      <div class="stat">
        <div class="label">{{ t("dashboard.successRate") }}</div>
        <div class="value">{{ successRate }}</div>
        <div class="hint">{{ t("dashboard.succeeded", { count: fmtNumber(summary?.succeeded) }) }}</div>
      </div>
      <div class="stat">
        <div class="label">{{ t("dashboard.failedCancelled") }}</div>
        <div class="value">
          {{ fmtNumber(summary?.failed) }} / {{ fmtNumber(summary?.cancelled) }}
        </div>
        <div class="hint">{{ t("dashboard.partial", { count: fmtNumber(summary?.partial) }) }}</div>
      </div>
      <div class="stat">
        <div class="label">{{ t("dashboard.totalTokens") }}</div>
        <div class="value">{{ fmtNumber(summary?.total_tokens) }}</div>
        <div class="hint">
          {{ t("dashboard.promptCompletion", {
            prompt: fmtNumber(summary?.prompt_tokens),
            completion: fmtNumber(summary?.completion_tokens),
          }) }}
        </div>
      </div>
      <div class="stat">
        <div class="label">{{ t("dashboard.revenue") }}</div>
        <div class="value">{{ fmtMicros(summary?.revenue_micros) }}</div>
        <div class="hint">{{ t("dashboard.settledBilling") }}</div>
      </div>
      <div class="stat">
        <div class="label">{{ t("dashboard.providerCost") }}</div>
        <div class="value">{{ fmtMicros(summary?.provider_cost_micros) }}</div>
        <div class="hint">{{ t("dashboard.margin", { margin: fmtMicros(marginMicros) }) }}</div>
      </div>
    </div>

    <div class="grid two">
      <div class="card">
        <div class="card-head">
          <div>
            <h2>{{ t("dashboard.requestsOverTime") }}</h2>
            <div class="card-sub">{{ t("dashboard.countPerBucket", { minutes: bucketMinutes }) }}</div>
          </div>
        </div>
        <div class="chart-legend">
          <span v-for="s in requestSeries" :key="s.name">
            <span class="swatch" :style="{ background: s.color }"></span>{{ s.name }}
          </span>
        </div>
        <LineChart :labels="labels" :series="requestSeries" :format-value="fmtNumber" :format-axis="fmtNumber" />
      </div>

      <div class="card">
        <div class="card-head">
          <div>
            <h2>{{ t("dashboard.tokensOverTime") }}</h2>
            <div class="card-sub">{{ t("dashboard.tokensPerBucket") }}</div>
          </div>
        </div>
        <div class="chart-legend">
          <span v-for="s in tokenSeries" :key="s.name">
            <span class="swatch" :style="{ background: s.color }"></span>{{ s.name }}
          </span>
        </div>
        <LineChart :labels="labels" :series="tokenSeries" :format-value="fmtNumber" :format-axis="fmtNumber" />
      </div>
    </div>

    <div class="card">
      <div class="card-head">
        <div>
          <h2>{{ t("dashboard.revenueVsCost") }}</h2>
          <div class="card-sub">{{ t("dashboard.microsNote") }}</div>
        </div>
      </div>
      <div class="chart-legend">
        <span v-for="s in moneySeries" :key="s.name">
          <span class="swatch" :style="{ background: s.color }"></span>{{ s.name }}
        </span>
      </div>
      <LineChart
        :labels="labels"
        :series="moneySeries"
        :format-value="(v) => fmtMicros(v)"
        :format-axis="(v) => fmtNumber(Math.round(v))"
      />
    </div>
  </div>
</template>
