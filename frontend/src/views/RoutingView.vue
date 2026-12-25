<script setup lang="ts">
import { computed, onMounted, reactive, ref } from "vue";
import { NetworkIcon, XIcon } from "@lucide/vue";
import { api, fmtTime } from "../api";
import type { RoutingPolicy } from "../types/api";
import { t, yesNo } from "../i18n";
import { toast } from "../store";
import { confirmDialog } from "../lib/confirm";
import { Button } from "@/components/ui/button";
import { Badge } from "@/components/ui/badge";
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
import StatusBadge from "../components/StatusBadge.vue";

interface ModelRoutingConfigView {
  show_provider_models: boolean;
  show_aggregate_models: boolean;
}

const policies = ref<RoutingPolicy[]>([]);
const availableModels = ref<string[]>([]);
const targetSearch = ref("");
const targetMenuOpen = ref(false);
const busy = ref(false);
const savingCatalog = ref(false);
const modelRouting = reactive<ModelRoutingConfigView>({
  show_provider_models: true,
  show_aggregate_models: true,
});
const form = reactive({
  id: "",
  customId: "",
  targets: [] as string[],
  enabled: true,
});

const customRoutes = computed(() =>
  policies.value.filter((policy) => Array.isArray(policy.config?.targets)),
);

async function load(): Promise<void> {
  try {
    const [routing, catalog, models] = await Promise.all([
      api<{ policies?: RoutingPolicy[] }>("/api/routing-policies"),
      api<ModelRoutingConfigView>("/api/model-routing-config"),
      api<{ models?: string[] }>("/api/model-catalog"),
    ]);
    policies.value = routing.policies || [];
    modelRouting.show_provider_models = Boolean(catalog.show_provider_models);
    modelRouting.show_aggregate_models = Boolean(catalog.show_aggregate_models);
    availableModels.value = models.models || [];
  } catch (e: any) {
    toast(e.message, "error");
  }
}

function reset(): void {
  Object.assign(form, { id: "", customId: "", targets: [], enabled: true });
  targetSearch.value = "";
}

function edit(policy: RoutingPolicy): void {
  Object.assign(form, {
    id: policy.id,
    customId: policy.model_pattern || "",
    targets: policyTargets(policy),
    enabled: policy.enabled,
  });
}

function policyTargets(policy: RoutingPolicy): string[] {
  const value = policy.config?.targets;
  return Array.isArray(value)
    ? value.filter((target): target is string => typeof target === "string")
    : [];
}

const filteredModels = computed(() => {
  const query = targetSearch.value.trim().toLowerCase();
  return availableModels.value
    .filter((model) => !form.targets.includes(model))
    .filter((model) => !query || model.toLowerCase().includes(query))
    .slice(0, 80);
});

function addTarget(model: string): void {
  const target = model.trim();
  if (!target || form.targets.includes(target)) return;
  form.targets.push(target);
  targetSearch.value = "";
  targetMenuOpen.value = true;
}

function removeTarget(model: string): void {
  form.targets = form.targets.filter((target) => target !== model);
}

function addTypedTarget(): void {
  addTarget(targetSearch.value);
}

function closeTargetMenu(): void {
  window.setTimeout(() => {
    targetMenuOpen.value = false;
  }, 150);
}

async function saveCatalog(): Promise<void> {
  savingCatalog.value = true;
  try {
    await api<ModelRoutingConfigView>("/api/model-routing-config", {
      method: "PUT",
      body: {
        show_provider_models: modelRouting.show_provider_models,
        show_aggregate_models: modelRouting.show_aggregate_models,
      },
    });
    toast(t("settings.modelRoutingSaved"), "success");
  } catch (e: any) {
    toast(e.message, "error");
  } finally {
    savingCatalog.value = false;
  }
}

async function save(): Promise<void> {
  const customId = form.customId.trim();
  const targets = form.targets;
  if (!customId) {
    toast(t("routing.customIdRequired"), "error");
    return;
  }
  if (!targets.length) {
    toast(t("routing.targetsRequired"), "error");
    return;
  }
  busy.value = true;
  try {
    const body = {
      name: customId,
      scope: "global",
      user_id: "",
      model_pattern: customId,
      strategy: "priority_weighted",
      max_attempts: 3,
      config: { targets },
      enabled: Boolean(form.enabled),
    };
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

async function remove(policy: RoutingPolicy): Promise<void> {
  const ok = await confirmDialog({
    title: t("routing.deleteConfirm", { name: policy.model_pattern }),
    confirmText: t("common.delete"),
  });
  if (!ok) return;
  try {
    await api(`/api/routing-policies/${policy.id}`, { method: "DELETE" });
    toast(t("routing.deleted"), "success");
    if (form.id === policy.id) reset();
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
        <CardTitle class="flex items-center gap-3">
          <NetworkIcon class="size-5 text-primary" />
          {{ t("settings.modelRoutingTitle") }}
        </CardTitle>
        <CardDescription>{{ t("settings.modelRoutingSubtitle") }}</CardDescription>
      </CardHeader>
      <CardContent class="grid gap-4">
        <div class="grid gap-3">
          <div class="flex items-center gap-3">
            <Switch id="routing-show-provider-models" v-model="modelRouting.show_provider_models" />
            <Label for="routing-show-provider-models">{{ t("settings.showProviderModels") }}</Label>
          </div>
          <div class="flex items-center gap-3">
            <Switch id="routing-show-aggregate-models" v-model="modelRouting.show_aggregate_models" />
            <Label for="routing-show-aggregate-models">{{ t("settings.showAggregateModels") }}</Label>
          </div>
        </div>
        <div>
          <Button :disabled="savingCatalog" @click="saveCatalog">
            {{ t("settings.modelRoutingSave") }}
          </Button>
        </div>
      </CardContent>
    </Card>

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
                <TableHead>{{ t("routing.customId") }}</TableHead>
                <TableHead>{{ t("routing.targetsLabel") }}</TableHead>
                <TableHead>{{ t("common.enabled") }}</TableHead>
                <TableHead>{{ t("common.updated") }}</TableHead>
                <TableHead class="text-right"></TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              <TableRow v-for="policy in customRoutes" :key="policy.id" :class="form.id === policy.id ? 'bg-muted/70' : ''">
                <TableCell class="font-medium font-mono text-sm">{{ policy.model_pattern }}</TableCell>
                <TableCell class="whitespace-pre-wrap font-mono text-xs">
                  {{ policyTargets(policy).join("\n") }}
                </TableCell>
                <TableCell>
                  <StatusBadge :status="policy.enabled ? 'active' : 'disabled'" :label="yesNo(policy.enabled)" />
                </TableCell>
                <TableCell>{{ fmtTime(policy.updated_at) }}</TableCell>
                <TableCell class="text-right">
                  <div class="flex justify-end gap-2">
                    <Button variant="outline" size="sm" @click="edit(policy)">{{ t("common.edit") }}</Button>
                    <Button variant="destructive" size="sm" @click="remove(policy)">{{ t("common.delete") }}</Button>
                  </div>
                </TableCell>
              </TableRow>
              <TableEmpty v-if="!customRoutes.length" :colspan="5">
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
          <div class="grid gap-2">
            <Label for="routing-custom-id">{{ t("routing.customId") }}</Label>
            <Input id="routing-custom-id" v-model="form.customId" :placeholder="t('routing.customIdPlaceholder')" required />
          </div>
          <div class="grid gap-2">
            <Label for="routing-targets">{{ t("routing.targetsLabel") }}</Label>
            <div class="relative">
              <div class="dark:bg-input/30 border-input focus-within:border-ring focus-within:ring-ring/50 flex min-h-9 flex-wrap items-center gap-2 rounded-md border bg-transparent px-2.5 py-1 shadow-xs transition-[color,box-shadow] focus-within:ring-3">
                <Badge v-for="target in form.targets" :key="target" variant="secondary" class="gap-1 font-mono text-xs">
                  {{ target }}
                  <button
                    type="button"
                    class="rounded-sm opacity-70 hover:opacity-100"
                    :aria-label="t('routing.removeTarget')"
                    @click.stop="removeTarget(target)"
                  >
                    <XIcon class="size-3" />
                  </button>
                </Badge>
                <Input
                  id="routing-targets"
                  v-model="targetSearch"
                  :placeholder="form.targets.length ? t('routing.targetSearchPlaceholder') : t('routing.targetsPlaceholder')"
                  class="!h-7 min-w-56 flex-1 !border-0 !bg-transparent !p-0 !shadow-none focus-visible:ring-0"
                  autocomplete="off"
                  @focus="targetMenuOpen = true"
                  @blur="closeTargetMenu"
                  @keydown.enter.prevent="addTypedTarget"
                />
              </div>
              <div v-if="targetMenuOpen" class="bg-popover text-popover-foreground ring-foreground/10 absolute z-20 mt-2 max-h-64 w-full overflow-auto rounded-md p-1 shadow-md ring-1">
                <button
                  v-for="model in filteredModels"
                  :key="model"
                  type="button"
                  class="block w-full rounded-sm px-3 py-2 text-left font-mono text-xs hover:bg-accent hover:text-accent-foreground"
                  @mousedown.prevent="addTarget(model)"
                >
                  {{ model }}
                </button>
                <button
                  v-if="targetSearch.trim() && !form.targets.includes(targetSearch.trim())"
                  type="button"
                  class="block w-full rounded-sm px-3 py-2 text-left text-sm text-primary hover:bg-accent"
                  @mousedown.prevent="addTypedTarget"
                >
                  {{ t("routing.addTarget", { target: targetSearch.trim() }) }}
                </button>
                <p v-if="!filteredModels.length && !targetSearch.trim()" class="px-3 py-2 text-xs text-muted-foreground">
                  {{ t("routing.noTargetModels") }}
                </p>
              </div>
            </div>
            <p class="text-xs text-muted-foreground">{{ t("routing.targetsHint") }}</p>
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
