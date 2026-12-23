<script setup>
import { onMounted, reactive, ref } from "vue";
import { api, fmtTime } from "../api.js";
import { t } from "../i18n.js";
import { toast } from "../store.js";
import { confirmDialog } from "../lib/confirm.js";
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
import {
  Table,
  TableBody,
  TableCell,
  TableEmpty,
  TableHead,
  TableHeader,
  TableRow,
} from "@/components/ui/table";

const versions = ref([]);
const busy = ref(false);

const FIELDS = [
  { key: "input_per_million_micros", labelKey: "pricing.field.inputPerMillion" },
  { key: "output_per_million_micros", labelKey: "pricing.field.outputPerMillion" },
  { key: "cache_read_per_million_micros", labelKey: "pricing.field.cacheReadPerMillion" },
  { key: "cache_write_per_million_micros", labelKey: "pricing.field.cacheWritePerMillion" },
  { key: "provider_input_per_million_micros", labelKey: "pricing.field.providerInputPerMillion" },
  { key: "provider_output_per_million_micros", labelKey: "pricing.field.providerOutputPerMillion" },
  { key: "provider_cache_read_per_million_micros", labelKey: "pricing.field.providerCacheReadPerMillion" },
];

function emptyForm() {
  return {
    id: "",
    model_pattern: "",
    provider: "",
    currency: "USD",
    effective_from: "",
    effective_to: "",
    input_per_million_micros: 0,
    output_per_million_micros: 0,
    cache_read_per_million_micros: 0,
    cache_write_per_million_micros: 0,
    provider_input_per_million_micros: 0,
    provider_output_per_million_micros: 0,
    provider_cache_read_per_million_micros: 0,
  };
}

const form = reactive(emptyForm());

async function load() {
  try {
    const res = await api("/admin/api/price-versions");
    versions.value = res.price_versions || [];
  } catch (e) {
    toast(e.message, "error");
  }
}

function reset() {
  Object.assign(form, emptyForm());
}

function edit(p) {
  Object.assign(form, emptyForm(), {
    ...p,
    provider: p.provider || "",
    effective_to: p.effective_to || "",
  });
}

async function save() {
  busy.value = true;
  try {
    const body = {
      model_pattern: form.model_pattern.trim(),
      provider: form.provider.trim(),
      currency: form.currency.trim() || "USD",
      effective_from: form.effective_from ? new Date(form.effective_from).toISOString() : new Date().toISOString(),
      effective_to: form.effective_to ? new Date(form.effective_to).toISOString() : "",
    };
    for (const f of FIELDS) body[f.key] = Math.round(Number(form[f.key]) || 0);
    if (!body.model_pattern) throw new Error(t("pricing.modelPatternRequired"));
    if (form.id) {
      await api(`/admin/api/price-versions/${form.id}`, { method: "PATCH", body });
      toast(t("pricing.updated"), "success");
    } else {
      await api("/admin/api/price-versions", { method: "POST", body });
      toast(t("pricing.created"), "success");
    }
    reset();
    await load();
  } catch (e) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function remove(p) {
  const ok = await confirmDialog({
    title: t("pricing.deleteConfirm", { pattern: p.model_pattern }),
    confirmText: t("common.delete"),
  });
  if (!ok) return;
  try {
    await api(`/admin/api/price-versions/${p.id}`, { method: "DELETE" });
    toast(t("pricing.deleted"), "success");
    if (form.id === p.id) reset();
    await load();
  } catch (e) {
    toast(e.message, "error");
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
          <Button variant="outline" size="sm" @click="reset">{{ t("pricing.new") }}</Button>
        </CardAction>
      </CardHeader>
      <CardContent>
        <div class="rounded-lg border">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>{{ t("pricing.modelPattern") }}</TableHead>
                <TableHead>{{ t("pricing.provider") }}</TableHead>
                <TableHead class="text-right">{{ t("pricing.input") }}</TableHead>
                <TableHead class="text-right">{{ t("pricing.output") }}</TableHead>
                <TableHead class="text-right">{{ t("pricing.cacheRead") }}</TableHead>
                <TableHead class="text-right">{{ t("pricing.cacheWrite") }}</TableHead>
                <TableHead class="text-right">{{ t("pricing.provInput") }}</TableHead>
                <TableHead class="text-right">{{ t("pricing.provOutput") }}</TableHead>
                <TableHead>{{ t("pricing.effectiveFrom") }}</TableHead>
                <TableHead>{{ t("pricing.effectiveTo") }}</TableHead>
                <TableHead class="text-right"></TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              <TableRow v-for="p in versions" :key="p.id" :class="form.id === p.id ? 'bg-muted/70' : ''">
                <TableCell class="font-mono text-xs font-medium">{{ p.model_pattern }}</TableCell>
                <TableCell>{{ p.provider || "*" }}</TableCell>
                <TableCell class="text-right tabular-nums">{{ p.input_per_million_micros }}</TableCell>
                <TableCell class="text-right tabular-nums">{{ p.output_per_million_micros }}</TableCell>
                <TableCell class="text-right tabular-nums">{{ p.cache_read_per_million_micros }}</TableCell>
                <TableCell class="text-right tabular-nums">{{ p.cache_write_per_million_micros }}</TableCell>
                <TableCell class="text-right tabular-nums">{{ p.provider_input_per_million_micros }}</TableCell>
                <TableCell class="text-right tabular-nums">{{ p.provider_output_per_million_micros }}</TableCell>
                <TableCell>{{ fmtTime(p.effective_from) }}</TableCell>
                <TableCell>{{ p.effective_to ? fmtTime(p.effective_to) : t("pricing.open") }}</TableCell>
                <TableCell class="text-right">
                  <div class="flex justify-end gap-2">
                    <Button variant="outline" size="sm" @click="edit(p)">{{ t("common.edit") }}</Button>
                    <Button variant="destructive" size="sm" @click="remove(p)">
                      {{ t("common.delete") }}
                    </Button>
                  </div>
                </TableCell>
              </TableRow>
              <TableEmpty v-if="!versions.length" :colspan="11">{{ t("pricing.empty") }}</TableEmpty>
            </TableBody>
          </Table>
        </div>
      </CardContent>
    </Card>

    <Card>
      <CardHeader>
        <CardTitle>{{ form.id ? t("pricing.editTitle") : t("pricing.createTitle") }}</CardTitle>
      </CardHeader>
      <CardContent>
        <form class="grid gap-4" @submit.prevent="save">
          <div class="grid gap-3 md:grid-cols-2 xl:grid-cols-5">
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
              <Label for="price-provider">{{ t("pricing.providerLabel") }}</Label>
              <Input
                id="price-provider"
                v-model="form.provider"
                :placeholder="t('pricing.providerPlaceholder')"
              />
            </div>
            <div class="grid gap-2">
              <Label for="price-currency">{{ t("pricing.currency") }}</Label>
              <Input id="price-currency" v-model="form.currency" placeholder="USD" />
            </div>
            <div class="grid gap-2">
              <Label for="price-from">{{ t("pricing.effectiveFrom") }}</Label>
              <Input id="price-from" v-model="form.effective_from" type="datetime-local" />
            </div>
            <div class="grid gap-2">
              <Label for="price-to">{{ t("pricing.effectiveToOptional") }}</Label>
              <Input id="price-to" v-model="form.effective_to" type="datetime-local" />
            </div>
          </div>
          <div class="grid grid-cols-2 gap-3 md:grid-cols-4 xl:grid-cols-7">
            <div v-for="f in FIELDS" :key="f.key" class="grid gap-2">
              <Label :for="`price-${f.key}`">{{ t(f.labelKey) }}</Label>
              <Input
                :id="`price-${f.key}`"
                v-model="form[f.key]"
                type="number"
                min="0"
                step="1"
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
