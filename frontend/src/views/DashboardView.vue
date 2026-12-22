<script setup>
import { computed, onMounted, onUnmounted, ref } from "vue";
import { api, fmtClock, fmtMicros, fmtNumber, fmtTime } from "../api.js";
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
  { hours: 24, label: "24h" },
  { hours: 6, label: "6h" },
  { hours: 1, label: "1h" },
];

const bucketMinutes = computed(() => (rangeHours.value <= 1 ? 1 : rangeHours.value <= 6 ? 5 : 15));
const bucketLabel = computed(() => `${bucketMinutes.value}m buckets · local timezone`);
const timezone = computed(() => {
  try {
    return Intl.DateTimeFormat().resolvedOptions().timeZone || "local time";
  } catch {
    return "local time";
  }
});

const labels = computed(() => buckets.value.map((b) => fmtClock(new Date(b.start).getTime())));

const requestSeries = computed(() => [
  { name: "Succeeded", color: "#2563eb", values: buckets.value.map((b) => b.succeeded) },
  { name: "Failed", color: "#dc2626", values: buckets.value.map((b) => b.failed) },
  { name: "Cancelled", color: "#d97706", values: buckets.value.map((b) => b.cancelled) },
  { name: "Partial", color: "#16a34a", values: buckets.value.map((b) => b.partial) },
]);

const tokenSeries = computed(() => [
  { name: "Prompt tokens", color: "#2563eb", values: buckets.value.map((b) => b.prompt_tokens) },
  { name: "Completion tokens", color: "#16a34a", values: buckets.value.map((b) => b.completion_tokens) },
]);

const moneySeries = computed(() => [
  { name: "Revenue (micros)", color: "#2563eb", values: buckets.value.map((b) => b.revenue_micros) },
  { name: "Provider cost (micros)", color: "#d97706", values: buckets.value.map((b) => b.provider_cost_micros) },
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
    error.value = e.message || "Failed to load statistics";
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
          <h2>Traffic overview</h2>
          <div class="card-sub">
            Aggregated from request, usage and billing records · {{ bucketLabel }} · {{ timezone }}
          </div>
        </div>
        <div class="btn-row">
          <button
            v-for="opt in rangeOptions"
            :key="opt.hours"
            class="btn small"
            :class="{ primary: rangeHours === opt.hours }"
            @click="selectRange(opt.hours)"
          >
            {{ opt.label }}
          </button>
          <button class="btn small" :disabled="loading" @click="load">Refresh</button>
        </div>
      </div>
      <div class="muted small">
        Last updated: {{ lastUpdated ? lastUpdated.toLocaleTimeString() : "-" }} · auto-refresh every 30s
      </div>
      <div v-if="error" class="error-box" style="margin-top: 10px">{{ error }}</div>
    </div>

    <div class="grid stats">
      <div class="stat">
        <div class="label">Requests</div>
        <div class="value">{{ fmtNumber(summary?.requests) }}</div>
        <div class="hint">last {{ rangeHours }}h</div>
      </div>
      <div class="stat">
        <div class="label">Success rate</div>
        <div class="value">{{ successRate }}</div>
        <div class="hint">{{ fmtNumber(summary?.succeeded) }} succeeded</div>
      </div>
      <div class="stat">
        <div class="label">Failed / Cancelled</div>
        <div class="value">
          {{ fmtNumber(summary?.failed) }} / {{ fmtNumber(summary?.cancelled) }}
        </div>
        <div class="hint">partial: {{ fmtNumber(summary?.partial) }}</div>
      </div>
      <div class="stat">
        <div class="label">Total tokens</div>
        <div class="value">{{ fmtNumber(summary?.total_tokens) }}</div>
        <div class="hint">
          prompt {{ fmtNumber(summary?.prompt_tokens) }} · completion
          {{ fmtNumber(summary?.completion_tokens) }}
        </div>
      </div>
      <div class="stat">
        <div class="label">Revenue</div>
        <div class="value">{{ fmtMicros(summary?.revenue_micros) }}</div>
        <div class="hint">settled billing records</div>
      </div>
      <div class="stat">
        <div class="label">Provider cost</div>
        <div class="value">{{ fmtMicros(summary?.provider_cost_micros) }}</div>
        <div class="hint">margin {{ fmtMicros(marginMicros) }}</div>
      </div>
    </div>

    <div class="grid two">
      <div class="card">
        <div class="card-head">
          <div>
            <h2>Requests over time</h2>
            <div class="card-sub">Count per {{ bucketMinutes }}-minute bucket</div>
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
            <h2>Tokens over time</h2>
            <div class="card-sub">Prompt and completion tokens per bucket</div>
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
          <h2>Revenue vs provider cost</h2>
          <div class="card-sub">Line values are in micros (1,000,000 micros = 1 currency unit)</div>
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
