import { nextTick } from "vue";

function expand(trigger: HTMLButtonElement) {
  if (trigger.getAttribute("aria-expanded") === "false") trigger.click();
}

// Native validation runs before submit. Only reveal the first invalid field in the form.
export function revealInvalidField(event: Event) {
  const field = event.target as HTMLInputElement;
  const trigger = field.closest("[data-config-section]")?.querySelector<HTMLButtonElement>("[data-config-trigger]");
  if (!trigger || trigger.getAttribute("aria-expanded") === "true") return;
  event.preventDefault();
  if (field.form?.querySelector(":invalid") !== field) return;
  expand(trigger);
  requestAnimationFrame(() => {
    if (!field.isConnected || trigger.getAttribute("aria-expanded") !== "true") return;
    field.focus();
    field.reportValidity();
  });
}

export async function revealConfigError(event: Event, section?: string) {
  const form = event.currentTarget as HTMLFormElement;
  await nextTick();
  const selector = section
    ? `[data-config-trigger="${CSS.escape(section)}"]`
    : "[data-config-trigger][data-invalid]";
  const trigger = form.querySelector<HTMLButtonElement>(selector);
  if (!trigger) return;
  expand(trigger);
  trigger.focus();
}
