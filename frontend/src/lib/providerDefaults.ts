import { t } from "../i18n";
import type { ProviderDefaults, ProviderTemplate } from "../types/api";
import { TIMEOUT_KEYS } from "./jsonForms";

export function inheritedConfig(
  defaults: ProviderDefaults,
  templates: ProviderTemplate[],
  templateIds: string[],
): ProviderDefaults {
  const byId = new Map(templates.map(template => [template.id, template]));
  const timeouts = { ...defaults.timeouts };
  const retry = { ...defaults.retry };
  const compaction = { ...defaults.compaction };

  for (const id of templateIds) {
    const template = byId.get(id);
    if (!template) continue;
    Object.assign(timeouts, template.timeouts);
    Object.assign(retry, template.retry);
    Object.assign(compaction, template.compaction);
  }

  // A zero timeout resets the field to the gateway default, even across templates.
  for (const key of TIMEOUT_KEYS) {
    if (timeouts[key] === 0) timeouts[key] = defaults.timeouts?.[key];
  }
  return { timeouts, retry, compaction };
}

export function inheritPlaceholder(value: unknown): string {
  if (value === undefined) return t("providers.inherit");
  if (typeof value === "boolean") value = t(value ? "forms.triStateOn" : "forms.triStateOff");
  if (value === null) value = t("forms.triStateOff");
  if (value === "") value = t("providers.inheritEmpty");
  return t("providers.inheritPlaceholder", { value: String(value) });
}
