<script setup lang="ts">
import { onMounted, reactive, ref } from "vue";
import { RefreshCwIcon } from "@lucide/vue";
import { api, parseJsonText, protocolLabel } from "../api";
import type { ProviderTemplate } from "../types/api";
import { enumLabel, t } from "../i18n";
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
import {
  Select,
  SelectContent,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from "@/components/ui/select";
import {
  Table,
  TableBody,
  TableCell,
  TableEmpty,
  TableHead,
  TableHeader,
  TableRow,
} from "@/components/ui/table";
import { Textarea } from "@/components/ui/textarea";
import StatusBadge from "../components/StatusBadge.vue";

const templates = ref<ProviderTemplate[]>([]);
const busy = ref(false);

const tplForm = reactive<{
  id: string;
  name: string;
  protocol: string;
  base_url: string;
  auth_style: string;
  model_mapping: string;
  capabilities: string;
  nonsecret_headers: string;
}>({
  id: "",
  name: "",
  protocol: "openai_chat",
  base_url: "",
  auth_style: "bearer",
  model_mapping: "{}",
  capabilities: '{"stream":true,"tools":true,"vision":false,"models":[]}',
  nonsecret_headers: "{}",
});

async function load(): Promise<void> {
  try {
    const res = await api<{ templates?: ProviderTemplate[] }>("/api/provider-templates");
    templates.value = res.templates || [];
  } catch (e: any) {
    toast(e.message, "error");
  }
}

function resetTemplateForm(): void {
  Object.assign(tplForm, {
    id: "",
    name: "",
    protocol: "openai_chat",
    base_url: "",
    auth_style: "bearer",
    model_mapping: "{}",
    capabilities: '{"stream":true,"tools":true,"vision":false,"models":[]}',
    nonsecret_headers: "{}",
  });
}

function editTemplate(tpl: ProviderTemplate): void {
  Object.assign(tplForm, {
    id: tpl.id,
    name: tpl.name,
    protocol: tpl.protocol,
    base_url: tpl.base_url,
    auth_style: tpl.auth_style || "bearer",
    model_mapping: JSON.stringify(tpl.model_mapping || {}, null, 2),
    capabilities: JSON.stringify(tpl.capabilities || {}, null, 2),
    nonsecret_headers: JSON.stringify(tpl.nonsecret_headers || {}, null, 2),
  });
}

async function saveTemplate(): Promise<void> {
  busy.value = true;
  try {
    const body = {
      name: tplForm.name.trim(),
      protocol: tplForm.protocol,
      base_url: tplForm.base_url.trim(),
      auth_style: tplForm.auth_style,
      model_mapping: parseJsonText(tplForm.model_mapping, {}),
      capabilities: parseJsonText(tplForm.capabilities, {}),
      nonsecret_headers: parseJsonText(tplForm.nonsecret_headers, {}),
    };
    if (!body.name || !body.base_url) throw new Error(t("providers.templateRequired"));
    if (tplForm.id) {
      await api(`/api/provider-templates/${tplForm.id}`, { method: "PATCH", body });
      toast(t("providers.templateUpdated"), "success");
    } else {
      await api("/api/provider-templates", { method: "POST", body });
      toast(t("providers.templateCreated"), "success");
    }
    resetTemplateForm();
    await load();
  } catch (e: any) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function deleteTemplate(tpl: ProviderTemplate): Promise<void> {
  const ok = await confirmDialog({
    title: t("providers.templateDeleteConfirm", { name: tpl.name }),
    confirmText: t("common.delete"),
  });
  if (!ok) return;
  try {
    await api(`/api/provider-templates/${tpl.id}`, { method: "DELETE" });
    toast(t("providers.templateDeleted"), "success");
    if (tplForm.id === tpl.id) resetTemplateForm();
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
        <CardTitle>{{ t("providers.templates") }}</CardTitle>
        <CardDescription>{{ t("providers.templatesSubtitle") }}</CardDescription>
        <CardAction>
          <div class="flex gap-2">
            <Button variant="outline" size="sm" @click="load">
              <RefreshCwIcon />
              {{ t("common.refresh") }}
            </Button>
            <Button variant="outline" size="sm" @click="resetTemplateForm">
              {{ t("providers.newTemplate") }}
            </Button>
          </div>
        </CardAction>
      </CardHeader>
      <CardContent class="grid gap-4">
        <div class="rounded-lg border">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>{{ t("common.name") }}</TableHead>
                <TableHead>{{ t("common.protocol") }}</TableHead>
                <TableHead>{{ t("providers.baseUrl") }}</TableHead>
                <TableHead>{{ t("providers.auth") }}</TableHead>
                <TableHead>{{ t("providers.capabilities") }}</TableHead>
                <TableHead class="text-right">{{ t("providers.version") }}</TableHead>
                <TableHead class="text-right"></TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              <TableRow
                v-for="tpl in templates"
                :key="tpl.id"
                :class="tplForm.id === tpl.id ? 'bg-muted/70' : ''"
              >
                <TableCell class="font-medium">
                  <div class="flex items-center gap-2">
                    <span>{{ tpl.name }}</span>
                    <StatusBadge v-if="tpl.id === 'default'" status="active" :label="t('providers.defaultTemplate')" />
                  </div>
                </TableCell>
                <TableCell>{{ protocolLabel(tpl.protocol) }}</TableCell>
                <TableCell class="font-mono text-xs">{{ tpl.base_url }}</TableCell>
                <TableCell>{{ tpl.auth_style }}</TableCell>
                <TableCell class="max-w-[260px] truncate font-mono text-xs">
                  {{ JSON.stringify(tpl.capabilities) }}
                </TableCell>
                <TableCell class="text-right tabular-nums">{{ tpl.config_version }}</TableCell>
                <TableCell class="text-right">
                  <div class="flex justify-end gap-2">
                    <template v-if="tpl.id !== 'default'">
                      <Button variant="outline" size="sm" @click="editTemplate(tpl)">
                        {{ t("common.edit") }}
                      </Button>
                      <Button variant="destructive" size="sm" @click="deleteTemplate(tpl)">
                        {{ t("common.delete") }}
                      </Button>
                    </template>
                    <span v-else class="text-xs text-muted-foreground">{{ t("providers.builtin") }}</span>
                  </div>
                </TableCell>
              </TableRow>
              <TableEmpty v-if="!templates.length" :colspan="7">
                {{ t("providers.noTemplates") }}
              </TableEmpty>
            </TableBody>
          </Table>
        </div>

        <form class="grid gap-4 rounded-lg border p-4" @submit.prevent="saveTemplate">
          <h3 class="font-medium">
            {{ tplForm.id ? t("providers.editTemplate") : t("providers.createTemplate") }}
          </h3>
          <div class="grid gap-3 md:grid-cols-2 xl:grid-cols-4">
            <div class="grid gap-2">
              <Label for="tpl-name">{{ t("common.name") }}</Label>
              <Input
                id="tpl-name"
                v-model="tplForm.name"
                :placeholder="t('providers.namePlaceholder')"
                required
              />
            </div>
            <div class="grid gap-2">
              <Label for="tpl-protocol">{{ t("common.protocol") }}</Label>
              <Select v-model="tplForm.protocol">
                <SelectTrigger id="tpl-protocol" class="w-full">
                  <SelectValue />
                </SelectTrigger>
                <SelectContent>
                  <SelectItem value="openai_chat">OpenAI Chat Completions</SelectItem>
                  <SelectItem value="openai_responses">OpenAI Responses</SelectItem>
                  <SelectItem value="anthropic_messages">Anthropic Messages</SelectItem>
                </SelectContent>
              </Select>
            </div>
            <div class="grid gap-2">
              <Label for="tpl-base-url">{{ t("providers.baseUrl") }}</Label>
              <Input
                id="tpl-base-url"
                v-model="tplForm.base_url"
                :placeholder="t('providers.baseUrlPlaceholder')"
                required
              />
            </div>
            <div class="grid gap-2">
              <Label for="tpl-auth-style">{{ t("providers.authStyle") }}</Label>
              <Select v-model="tplForm.auth_style">
                <SelectTrigger id="tpl-auth-style" class="w-full">
                  <SelectValue />
                </SelectTrigger>
                <SelectContent>
                  <SelectItem value="bearer">bearer</SelectItem>
                  <SelectItem value="x-api-key">x-api-key</SelectItem>
                </SelectContent>
              </Select>
            </div>
          </div>
          <div class="grid gap-3 lg:grid-cols-3">
            <div class="grid gap-2">
              <Label for="tpl-model-mapping">{{ t("providers.modelMapping") }}</Label>
              <Textarea
                id="tpl-model-mapping"
                v-model="tplForm.model_mapping"
                rows="3"
                class="font-mono text-xs"
              />
            </div>
            <div class="grid gap-2">
              <Label for="tpl-capabilities">{{ t("providers.capabilitiesLabel") }}</Label>
              <Textarea
                id="tpl-capabilities"
                v-model="tplForm.capabilities"
                rows="3"
                class="font-mono text-xs"
              />
            </div>
            <div class="grid gap-2">
              <Label for="tpl-headers">{{ t("providers.nonsecretHeaders") }}</Label>
              <Textarea
                id="tpl-headers"
                v-model="tplForm.nonsecret_headers"
                rows="3"
                class="font-mono text-xs"
              />
            </div>
          </div>
          <div class="flex flex-wrap gap-2">
            <Button type="submit" :disabled="busy">
              {{ tplForm.id ? t("providers.saveTemplate") : t("providers.createTemplateAction") }}
            </Button>
            <Button v-if="tplForm.id" type="button" variant="outline" @click="resetTemplateForm">
              {{ t("common.cancel") }}
            </Button>
          </div>
        </form>
      </CardContent>
    </Card>
  </div>
</template>
