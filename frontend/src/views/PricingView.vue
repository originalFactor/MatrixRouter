<script setup lang="ts">
import { computed, onMounted, reactive, ref } from "vue";
import { RefreshCwIcon } from "@lucide/vue";
import { api, fmtUsdRateFromMicros, parseUsdRateToMicros } from "../api";
import type { PriceVersion } from "../types/api";
import { t } from "../i18n";
import { toast } from "../store";
import { confirmDialog } from "../lib/confirm";
import { Button } from "@/components/ui/button";
import {
  Card,
  CardAction,
  CardContent,
  CardDescription,
  CardHeader,
  CardTitle,
} from "@/components/ui/card";
import { Input } from "@/components/ui/input";
import { Label } from "@/components/ui/label";
import { Textarea } from "@/components/ui/textarea";
import DataPagination from "@/components/ui/pagination/DataPagination.vue";
import {
  Table,
  TableBody,
  TableCell,
  TableEmpty,
  TableHead,
  TableHeader,
  TableRow,
} from "@/components/ui/table";

const PAGE_SIZE = 20;

const versions = ref<PriceVersion[]>([]);
const total = ref(0);
const page = ref(1);
const loading = ref(false);
const busy = ref(false);
const syncing = ref(false);

const FIELDS: Array<{ key: PriceFormField; labelKey: string }> = [
  { key: "input_usd", labelKey: "pricing.field.inputPerMillion" },
  { key: "output_usd", labelKey: "pricing.field.outputPerMillion" },
  { key: "cache_read_usd", labelKey: "pricing.field.cacheReadPerMillion" },
  { key: "cache_write_usd", labelKey: "pricing.field.cacheWritePerMillion" },
];

type PriceFormField = "input_usd" | "output_usd" | "cache_read_usd" | "cache_write_usd";

interface PriceForm {
  id: string;
  model_pattern: string;
  crons_text: string;
  input_usd: string;
  output_usd: string;
  cache_read_usd: string;
  cache_write_usd: string;
}

function parseCronText(text: string): string[] {
  return String(text || "")
    .split(/\r?\n/)
    .map((line) => line.trim())
    .filter((line) => line.length > 0);
}

function emptyForm(): PriceForm {
  return {
    id: "",
    model_pattern: "",
    crons_text: "",
    input_usd: "0",
    output_usd: "0",
    cache_read_usd: "0",
    cache_write_usd: "0",
  };
}

const form = reactive(emptyForm());
const totalPages = computed(() => Math.max(1, Math.ceil(total.value / PAGE_SIZE)));

async function load(): Promise<void> {
  loading.value = true;
  try {
    const params = new URLSearchParams({
      limit: String(PAGE_SIZE),
      offset: String((page.value - 1) * PAGE_SIZE),
    });
    const res = await api<{ price_versions?: PriceVersion[]; total?: number }>(
      `/api/price-versions?${params.toString()}`,
    );
    versions.value = res.price_versions || [];
    total.value = Number.isFinite(res.total) ? Number(res.total) : versions.value.length;
    // If a delete/sync shrank the list, clamp back to a valid page.
    if (total.value > 0 && page.value > totalPages.value) {
      page.value = totalPages.value;
      await load();
    }
  } catch (e: any) {
    toast(e.message, "error");
  } finally {
    loading.value = false;
  }
}

function setPage(p: number): void {
  page.value = p;
  load();
}

function reset(): void {
  Object.assign(form, emptyForm());
}

function edit(p: PriceVersion): void {
  Object.assign(form, emptyForm(), {
    ...p,
    crons_text: (p.effective_crons || []).join("\n"),
    input_usd: fmtUsdRateFromMicros(p.input_per_million_micros),
    output_usd: fmtUsdRateFromMicros(p.output_per_million_micros),
    cache_read_usd: fmtUsdRateFromMicros(p.cache_read_per_million_micros),
    cache_write_usd: fmtUsdRateFromMicros(p.cache_write_per_million_micros),
  });
}

async function save(): Promise<void> {
  busy.value = true;
  try {
    const body = {
      model_pattern: form.model_pattern.trim(),
      effective_crons: parseCronText(form.crons_text),
      input_per_million_micros: parseUsdRateToMicros(form.input_usd),
      output_per_million_micros: parseUsdRateToMicros(form.output_usd),
      cache_read_per_million_micros: parseUsdRateToMicros(form.cache_read_usd),
      cache_write_per_million_micros: parseUsdRateToMicros(form.cache_write_usd),
    };
    if (!body.model_pattern) throw new Error(t("pricing.modelPatternRequired"));
    if (form.id) {
      await api(`/api/price-versions/${form.id}`, { method: "PATCH", body });
      toast(t("pricing.updated"), "success");
    } else {
      await api("/api/price-versions", { method: "POST", body });
      toast(t("pricing.created"), "success");
    }
    reset();
    await load();
  } catch (e: any) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function remove(p: PriceVersion): Promise<void> {
  const ok = await confirmDialog({
    title: t("pricing.deleteConfirm", { pattern: p.model_pattern }),
    confirmText: t("common.delete"),
  });
  if (!ok) return;
  try {
    await api(`/api/price-versions/${p.id}`, { method: "DELETE" });
    toast(t("pricing.deleted"), "success");
    if (form.id === p.id) reset();
    await load();
  } catch (e: any) {
    toast(e.message, "error");
  }
}

async function syncCatalog(): Promise<void> {
  syncing.value = true;
  try {
    const res = await api<{ created?: number; updated?: number; unchanged?: number }>(
      "/api/price-versions/sync-catalog",
      { method: "POST", body: {} },
    );
    toast(
      t("pricing.syncResult", {
        created: res.created ?? 0,
        updated: res.updated ?? 0,
        unchanged: res.unchanged ?? 0,
      }),
      "success",
    );
    await load();
  } catch (e: any) {
    toast(e.message, "error");
  } finally {
    syncing.value = false;
  }
}

onMounted(load);
</script>

<template>
  <div class="grid gap-6">
    <Card>
      <CardHeader>
        <CardTitle>{{ t("pricing.title") }}</CardTitle>
        <CardDescription>{{ t("pricing.subtitle") }}</CardDescription>
        <CardAction>
          <div class="flex flex-wrap gap-2">
            <Button variant="outline" size="sm" :disabled="syncing" @click="syncCatalog">
              <RefreshCwIcon :class="{ 'animate-spin': syncing }" />
              {{ t("pricing.syncCatalog") }}
            </Button>
            <Button variant="outline" size="sm" @click="reset">{{ t("pricing.new") }}</Button>
          </div>
        </CardAction>
      </CardHeader>
      <CardContent>
        <div class="rounded-lg border">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>{{ t("pricing.modelPattern") }}</TableHead>
                <TableHead class="text-right">{{ t("pricing.input") }}</TableHead>
                <TableHead class="text-right">{{ t("pricing.output") }}</TableHead>
                <TableHead class="text-right">{{ t("pricing.cacheRead") }}</TableHead>
                <TableHead class="text-right">{{ t("pricing.cacheWrite") }}</TableHead>
                <TableHead>{{ t("pricing.effectiveCron") }}</TableHead>
                <TableHead class="text-right"></TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              <TableRow v-for="p in versions" :key="p.id" :class="form.id === p.id ? 'bg-muted/70' : ''">
                <TableCell class="font-mono text-xs font-medium">{{ p.model_pattern }}</TableCell>
                <TableCell class="text-right tabular-nums">{{ fmtUsdRateFromMicros(p.input_per_million_micros) }}</TableCell>
                <TableCell class="text-right tabular-nums">{{ fmtUsdRateFromMicros(p.output_per_million_micros) }}</TableCell>
                <TableCell class="text-right tabular-nums">{{ fmtUsdRateFromMicros(p.cache_read_per_million_micros) }}</TableCell>
                <TableCell class="text-right tabular-nums">{{ fmtUsdRateFromMicros(p.cache_write_per_million_micros) }}</TableCell>
                <TableCell class="font-mono text-xs">
                  <div v-if="p.effective_crons && p.effective_crons.length" class="grid gap-0.5">
                    <span v-for="(c, idx) in p.effective_crons" :key="idx">{{ c }}</span>
                  </div>
                  <span v-else class="text-muted-foreground">{{ t("pricing.alwaysActive") }}</span>
                </TableCell>
                <TableCell class="text-right">
                  <div class="flex justify-end gap-2">
                    <Button variant="outline" size="sm" @click="edit(p)">{{ t("common.edit") }}</Button>
                    <Button variant="destructive" size="sm" @click="remove(p)">
                      {{ t("common.delete") }}
                    </Button>
                  </div>
                </TableCell>
              </TableRow>
              <TableEmpty v-if="!versions.length && !loading" :colspan="7">{{ t("pricing.empty") }}</TableEmpty>
            </TableBody>
          </Table>
        </div>
        <DataPagination
          v-if="total > 0"
          :page="page"
          :page-size="PAGE_SIZE"
          :total="total"
          @update:page="setPage"
        />
      </CardContent>
    </Card>

    <Card>
      <CardHeader>
        <CardTitle>{{ form.id ? t("pricing.editTitle") : t("pricing.createTitle") }}</CardTitle>
      </CardHeader>
      <CardContent>
        <form class="grid gap-4" @submit.prevent="save">
          <div class="grid gap-3 md:grid-cols-2">
            <div class="grid gap-2">
              <Label for="price-pattern">{{ t("pricing.modelPatternLabel") }}</Label>
              <Input
                id="price-pattern"
                v-model="form.model_pattern"
                :placeholder="t('pricing.modelPatternPlaceholder')"
                required
              />
            </div>
            <div class="grid gap-2">
              <Label for="price-crons">{{ t("pricing.effectiveCronLabel") }}</Label>
              <Textarea
                id="price-crons"
                v-model="form.crons_text"
                rows="3"
                :placeholder="t('pricing.effectiveCronPlaceholder')"
              />
            </div>
          </div>
          <div class="grid grid-cols-2 gap-3 md:grid-cols-4">
            <div v-for="f in FIELDS" :key="f.key" class="grid gap-2">
              <Label :for="`price-${f.key}`">{{ t(f.labelKey) }}</Label>
              <Input
                :id="`price-${f.key}`"
                v-model="form[f.key]"
                type="number"
                min="0"
                step="0.000001"
              />
            </div>
          </div>
          <div class="flex flex-wrap gap-2">
            <Button type="submit" :disabled="busy">
              {{ form.id ? t("pricing.save") : t("pricing.create") }}
            </Button>
            <Button v-if="form.id" type="button" variant="outline" @click="reset">
              {{ t("common.cancel") }}
            </Button>
          </div>
        </form>
      </CardContent>
    </Card>
  </div>
</template>
