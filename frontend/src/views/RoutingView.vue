<script setup lang="ts">
import { onMounted, reactive, ref } from "vue";
import { api, fmtTime } from "../api";
import type { RoutingPolicy } from "../types/api";
import { enumLabel, t, yesNo } from "../i18n";
import { revealConfigError } from "../lib/configMenu";
import { toast } from "../store";
import { confirmDialog } from "../lib/confirm";
import {
  createJsonField,
  firstError,
  routingConfigCodec,
  type JsonObject,
  type JsonFieldController,
  type RoutingConfigForm,
} from "../lib/jsonForms";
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
  Select,
  SelectContent,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from "@/components/ui/select";
import { Switch } from "@/components/ui/switch";
import {
  Table,
  TableBody,
  TableCell,
  TableEmpty,
  TableHead,
  TableHeader,
  TableRow,
} from "@/components/ui/table";
import AdvancedJsonField from "../components/AdvancedJsonField.vue";
import RoutingConfigFields from "../components/RoutingConfigFields.vue";
import StatusBadge from "../components/StatusBadge.vue";

const policies = ref<RoutingPolicy[]>([]);
const busy = ref(false);
const form = reactive({
  id: "",
  name: "",
  scope: "global",
  user_id: "",
  model_pattern: "*",
  strategy: "priority_weighted",
  max_attempts: 3,
  config: createJsonField(routingConfigCodec, {}) as JsonFieldController<
    RoutingConfigForm,
    JsonObject
  >,
  enabled: true,
});

async function load(): Promise<void> {
  try {
    const res = await api<{ policies?: RoutingPolicy[] }>("/api/routing-policies");
    policies.value = res.policies || [];
  } catch (e: any) {
    toast(e.message, "error");
  }
}

function reset(): void {
  Object.assign(form, {
    id: "",
    name: "",
    scope: "global",
    user_id: "",
    model_pattern: "*",
    strategy: "priority_weighted",
    max_attempts: 3,
    config: createJsonField(routingConfigCodec, {}),
    enabled: true,
  });
}

function edit(p: RoutingPolicy): void {
  Object.assign(form, {
    id: p.id,
    name: p.name,
    scope: p.scope,
    user_id: p.user_id || "",
    model_pattern: p.model_pattern || "*",
    strategy: p.strategy,
    max_attempts: p.max_attempts,
    enabled: p.enabled,
  });
  form.config.load(p.config || {});
}

async function save(event: Event): Promise<void> {
  const fieldError = firstError([form.config.validate()]);
  if (fieldError) {
    void revealConfigError(event);
    toast(fieldError, "error");
    return;
  }
  busy.value = true;
  try {
    const body = {
      name: form.name.trim(),
      scope: form.scope,
      user_id: form.scope === "user" || form.scope === "user_model" ? form.user_id.trim() : "",
      model_pattern: form.scope === "model" || form.scope === "user_model" ? form.model_pattern.trim() : "*",
      strategy: form.strategy,
      max_attempts: Number(form.max_attempts),
      config: form.config.serialize(),
      enabled: Boolean(form.enabled),
    };
    if (!body.name) throw new Error(t("routing.nameRequired"));
    if (form.id) {
      await api(`/api/routing-policies/${form.id}`, { method: "PATCH", body });
      toast(t("routing.updated"), "success");
    } else {
      await api("/api/routing-policies", { method: "POST", body });
      toast(t("routing.created"), "success");
    }
    reset();
    await load();
  } catch (e: any) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function remove(p: RoutingPolicy): Promise<void> {
  const ok = await confirmDialog({
    title: t("routing.deleteConfirm", { name: p.name }),
    confirmText: t("common.delete"),
  });
  if (!ok) return;
  try {
    await api(`/api/routing-policies/${p.id}`, { method: "DELETE" });
    toast(t("routing.deleted"), "success");
    if (form.id === p.id) reset();
    await load();
  } catch (e: any) {
    toast(e.message, "error");
  }
}

onMounted(load);
</script>

<template>
  <div class="grid gap-6">
    <Card>
      <CardHeader>
        <CardTitle>{{ t("routing.title") }}</CardTitle>
        <CardDescription>{{ t("routing.subtitle") }}</CardDescription>
        <CardAction>
          <Button variant="outline" size="sm" @click="reset">{{ t("routing.newPolicy") }}</Button>
        </CardAction>
      </CardHeader>
      <CardContent>
        <div class="rounded-lg border">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>{{ t("common.name") }}</TableHead>
                <TableHead>{{ t("routing.scope") }}</TableHead>
                <TableHead>{{ t("common.userId") }}</TableHead>
                <TableHead>{{ t("routing.modelPattern") }}</TableHead>
                <TableHead>{{ t("routing.strategy") }}</TableHead>
                <TableHead class="text-right">{{ t("routing.maxAttempts") }}</TableHead>
                <TableHead>{{ t("common.enabled") }}</TableHead>
                <TableHead>{{ t("common.updated") }}</TableHead>
                <TableHead class="text-right"></TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              <TableRow v-for="p in policies" :key="p.id" :class="form.id === p.id ? 'bg-muted/70' : ''">
                <TableCell class="font-medium">{{ p.name }}</TableCell>
                <TableCell>{{ enumLabel("scope", p.scope) }}</TableCell>
                <TableCell class="font-mono text-xs">{{ p.user_id || "-" }}</TableCell>
                <TableCell class="font-mono text-xs">{{ p.model_pattern }}</TableCell>
                <TableCell>{{ enumLabel("strategy", p.strategy) }}</TableCell>
                <TableCell class="text-right tabular-nums">{{ p.max_attempts }}</TableCell>
                <TableCell>
                  <StatusBadge
                    :status="p.enabled ? 'active' : 'disabled'"
                    :label="yesNo(p.enabled)"
                  />
                </TableCell>
                <TableCell>{{ fmtTime(p.updated_at) }}</TableCell>
                <TableCell class="text-right">
                  <div class="flex justify-end gap-2">
                    <Button variant="outline" size="sm" @click="edit(p)">{{ t("common.edit") }}</Button>
                    <Button variant="destructive" size="sm" @click="remove(p)">
                      {{ t("common.delete") }}
                    </Button>
                  </div>
                </TableCell>
              </TableRow>
              <TableEmpty v-if="!policies.length" :colspan="9">
                {{ t("routing.noPolicies") }}
              </TableEmpty>
            </TableBody>
          </Table>
        </div>
      </CardContent>
    </Card>

    <Card>
      <CardHeader>
        <CardTitle>{{ form.id ? t("routing.editTitle") : t("routing.createTitle") }}</CardTitle>
      </CardHeader>
      <CardContent>
        <form class="grid gap-4" @submit.prevent="save">
          <div class="grid gap-3 md:grid-cols-2 xl:grid-cols-3">
            <div class="grid gap-2">
              <Label for="routing-name">{{ t("common.name") }}</Label>
              <Input
                id="routing-name"
                v-model="form.name"
                :placeholder="t('routing.namePlaceholder')"
                required
              />
            </div>
            <div class="grid gap-2">
              <Label for="routing-scope">{{ t("routing.scope") }}</Label>
              <Select v-model="form.scope">
                <SelectTrigger id="routing-scope" class="w-full">
                  <SelectValue />
                </SelectTrigger>
                <SelectContent>
                  <SelectItem value="global">{{ enumLabel("scope", "global") }}</SelectItem>
                  <SelectItem value="user">{{ enumLabel("scope", "user") }}</SelectItem>
                  <SelectItem value="model">{{ enumLabel("scope", "model") }}</SelectItem>
                  <SelectItem value="user_model">{{ enumLabel("scope", "user_model") }}</SelectItem>
                </SelectContent>
              </Select>
            </div>
            <div class="grid gap-2">
              <Label for="routing-user">{{ t("routing.userIdLabel") }}</Label>
              <Input
                id="routing-user"
                v-model="form.user_id"
                :placeholder="t('common.optional')"
              />
            </div>
            <div class="grid gap-2">
              <Label for="routing-pattern">{{ t("routing.modelPatternLabel") }}</Label>
              <Input
                id="routing-pattern"
                v-model="form.model_pattern"
                :placeholder="t('routing.modelPatternPlaceholder')"
              />
            </div>
            <div class="grid gap-2">
              <Label for="routing-strategy">{{ t("routing.strategy") }}</Label>
              <Select v-model="form.strategy">
                <SelectTrigger id="routing-strategy" class="w-full">
                  <SelectValue />
                </SelectTrigger>
                <SelectContent>
                  <SelectItem value="priority_weighted">
                    {{ enumLabel("strategy", "priority_weighted") }}
                  </SelectItem>
                </SelectContent>
              </Select>
            </div>
            <div class="grid gap-2">
              <Label for="routing-attempts">{{ t("routing.maxAttempts") }}</Label>
              <Input
                id="routing-attempts"
                v-model="form.max_attempts"
                type="number"
                min="1"
                max="10"
              />
            </div>
          </div>
          <div class="rounded-lg border p-3">
            <AdvancedJsonField
              :controller="form.config"
              :label="t('routing.configLabel')"
              :hint="t('routing.configHint')"
              :rows="8"
            >
              <RoutingConfigFields :form="form.config.form" id-prefix="routing-cfg" />
            </AdvancedJsonField>
          </div>
          <div class="flex items-center gap-2">
            <Switch id="routing-enabled" v-model="form.enabled" />
            <Label for="routing-enabled">{{ t("common.enabled") }}</Label>
          </div>
          <div class="flex flex-wrap gap-2">
            <Button type="submit" :disabled="busy">
              {{ form.id ? t("routing.savePolicy") : t("routing.createPolicy") }}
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
