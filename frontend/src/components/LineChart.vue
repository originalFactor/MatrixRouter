<script setup>
import { computed } from "vue";
import { t } from "../i18n.js";

const props = defineProps({
  labels: { type: Array, default: () => [] },
  series: { type: Array, default: () => [] },
  height: { type: Number, default: 210 },
  formatValue: { type: Function, default: (v) => String(v) },
  formatAxis: { type: Function, default: (v) => String(v) },
});

const W = 680;
const padL = 58;
const padR = 14;
const padT = 12;
const padB = 26;

const plotW = W - padL - padR;
const plotH = computed(() => props.height - padT - padB);

const maxValue = computed(() => {
  let m = 0;
  for (const s of props.series) {
    for (const v of s.values || []) {
      const n = Number(v);
      if (Number.isFinite(n) && n > m) m = n;
    }
  }
  if (m <= 0) return 4;
  const rough = m / 4;
  const pow = Math.pow(10, Math.floor(Math.log10(rough)));
  const mult = [1, 2, 2.5, 5, 10].find((x) => x * pow >= rough) || 10;
  return mult * pow * 4;
});

const ticks = computed(() => {
  const out = [];
  for (let i = 0; i <= 4; i++) {
    const v = (maxValue.value / 4) * i;
    out.push({ value: v, y: padT + plotH.value - (v / maxValue.value) * plotH.value });
  }
  return out;
});

const count = computed(() => props.labels.length);

function xAt(i) {
  const n = count.value;
  if (n <= 1) return padL + plotW / 2;
  return padL + (i / (n - 1)) * plotW;
}

function yAt(v) {
  const n = Number(v) || 0;
  return padT + plotH.value - (n / maxValue.value) * plotH.value;
}

const rendered = computed(() =>
  props.series.map((s) => {
    const values = s.values || [];
    const points = values.map((v, i) => `${xAt(i).toFixed(1)},${yAt(v).toFixed(1)}`).join(" ");
    const dots = values.map((v, i) => ({
      cx: xAt(i),
      cy: yAt(v),
      value: v,
      label: props.labels[i] ?? "",
    }));
    return { ...s, points, dots };
  }),
);

const xLabels = computed(() => {
  const n = count.value;
  if (n === 0) return [];
  const idx = n === 1 ? [0] : [0, Math.floor((n - 1) / 2), n - 1];
  return [...new Set(idx)].map((i) => ({ i, x: xAt(i), text: props.labels[i] }));
});

const hasData = computed(() => props.series.some((s) => (s.values || []).some((v) => Number(v) > 0)));
</script>

<template>
  <div>
    <div v-if="!labels.length" class="empty">{{ t("chart.noData") }}</div>
    <svg v-else :viewBox="`0 0 ${W} ${height}`" class="line-chart" role="img">
      <g v-for="t in ticks" :key="t.value">
        <line class="grid-line" :x1="padL" :x2="W - padR" :y1="t.y" :y2="t.y" />
        <text :x="padL - 8" :y="t.y + 3" text-anchor="end">{{ formatAxis(t.value) }}</text>
      </g>
      <text
        v-for="l in xLabels"
        :key="l.i"
        :x="l.x"
        :y="height - 7"
        :text-anchor="l.i === 0 ? 'start' : l.i === labels.length - 1 ? 'end' : 'middle'"
      >
        {{ l.text }}
      </text>
      <g v-for="s in rendered" :key="s.name">
        <polyline
          v-if="s.points"
          :points="s.points"
          fill="none"
          :stroke="s.color"
          stroke-width="2"
          stroke-linejoin="round"
          stroke-linecap="round"
        />
        <template v-if="s.dots.length <= 120">
          <circle v-for="(d, i) in s.dots" :key="i" :cx="d.cx" :cy="d.cy" r="2.4" :fill="s.color">
            <title>{{ d.label }} · {{ s.name }}: {{ formatValue(d.value) }}</title>
          </circle>
        </template>
      </g>
      <text v-if="!hasData" :x="padL + plotW / 2" :y="padT + plotH / 2" text-anchor="middle">
        {{ t("chart.noActivity") }}
      </text>
    </svg>
  </div>
</template>
