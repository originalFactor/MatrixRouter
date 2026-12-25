import { describe, expect, it } from "vitest";
import { flushPromises, mount } from "@vue/test-utils";
import RoutingConfigFields from "./RoutingConfigFields.vue";
import AdvancedJsonField from "../components/AdvancedJsonField.vue";
import TagListEditor from "../components/TagListEditor.vue";
import KeyValueEditor from "../components/KeyValueEditor.vue";
import {
  routingConfigCodec,
  timeoutsCodec,
  createJsonField,
  headerNameError,
  headerValueError,
  keyValueFromJson,
  type KeyValueRow,
} from "../lib/jsonForms";

function mountVModel(component: any, initial: any, extraProps: Record<string, unknown> = {}) {
  const wrapper: any = mount(component, {
    props: {
      modelValue: initial,
      "onUpdate:modelValue": (value: unknown) => wrapper.setProps({ modelValue: value }),
      ...extraProps,
    },
  });
  return wrapper;
}

describe("TagListEditor", () => {
  it("adds with Enter and comma, removes with x and dedupes paste", async () => {
    const wrapper = mountVModel(TagListEditor, ["a", "b"]);
    const input = wrapper.find("input");

    await input.setValue("c");
    await input.trigger("keydown", { key: "Enter" });
    expect(wrapper.props("modelValue")).toEqual(["a", "b", "c"]);

    await input.setValue("d,e");
    expect(wrapper.props("modelValue")).toEqual(["a", "b", "c", "d"]);
    expect((input.element as HTMLInputElement).value).toBe("e");
    await input.trigger("keydown", { key: "Enter" });
    expect(wrapper.props("modelValue")).toEqual(["a", "b", "c", "d", "e"]);

    const paste = new Event("paste", { bubbles: true, cancelable: true });
    Object.defineProperty(paste, "clipboardData", {
      value: { getData: () => "x\ny\nx\na" },
    });
    await input.trigger("paste", {
      clipboardData: { getData: () => "x\ny\nx\na" },
    });
    expect(wrapper.props("modelValue")).toEqual(["a", "b", "c", "d", "e", "x", "y"]);
    expect(paste.defaultPrevented).toBe(false);

    const removeButtons = wrapper.findAll("button[aria-label^='Remove']");
    expect(removeButtons.length).toBeGreaterThan(0);
    await removeButtons[0].trigger("click");
    expect(wrapper.props("modelValue")).toEqual(["b", "c", "d", "e", "x", "y"]);
  });

  it("validates each item and renders the error on that item", async () => {
    const wrapper = mount(TagListEditor, {
      props: {
        modelValue: ["https://ok.example/v1", "not-a-url"],
        validateItem: (value: string) => (value.startsWith("https://") ? null : "Invalid URL"),
      },
    });
    expect(wrapper.text()).toContain("Invalid URL");
    expect(wrapper.findAll("span.border-destructive").length).toBe(1);
  });

  it("supports inputOnly add mode with dedupe against existing values", async () => {
    const wrapper = mount(TagListEditor, {
      props: {
        modelValue: [],
        inputOnly: true,
        existing: ["a"],
        allowComma: true,
      },
    });
    const input = wrapper.find("input");
    await input.setValue("a,b,c");
    expect(wrapper.emitted("add")?.at(-1)).toEqual([["b"]]);
    await input.trigger("keydown", { key: "Enter" });
    expect(wrapper.emitted("add")?.at(-1)).toEqual([["c"]]);
  });

  it("does not split cron expressions on commas when allowComma is false", async () => {
    const wrapper = mountVModel(TagListEditor, [], { allowComma: false });
    const input = wrapper.find("input");
    await input.setValue("0,30 * * * *");
    expect(wrapper.props("modelValue")).toEqual([]);
    await input.trigger("keydown", { key: "Enter" });
    expect(wrapper.props("modelValue")).toEqual(["0,30 * * * *"]);
  });
});

describe("KeyValueEditor", () => {
  it("renders rows, adds and removes rows, and supports string-only mode", async () => {
    const rows: KeyValueRow[] = keyValueFromJson({ "X-A": "1", "X-B": "2" }).rows;
    const wrapper = mountVModel(KeyValueEditor, rows, { stringOnly: true });
    expect(wrapper.findAll("input").length).toBe(4);
    expect(wrapper.text()).not.toContain("Type");

    const addButton = wrapper
      .findAll("button")
      .find((button: any) => button.text().includes("Add row"))!;
    await addButton.trigger("click");
    expect(wrapper.props("modelValue")).toHaveLength(3);
    expect(wrapper.props("modelValue")[2].key).toBe("");

    const removeButtons = wrapper.findAll("button[aria-label='Remove']");
    await removeButtons[0].trigger("click");
    expect(wrapper.props("modelValue")).toHaveLength(2);
    expect(wrapper.props("modelValue").map((row: KeyValueRow) => row.key)).toEqual(["X-B", ""]);
  });

  it("marks duplicate keys and invalid headers red", async () => {
    const rows: KeyValueRow[] = [
      { id: "a", key: "X-Dup", type: "string", value: "1" },
      { id: "b", key: "X-Dup", type: "string", value: "2" },
      { id: "c", key: "Bad Header", type: "string", value: "a\r\nb" },
    ];
    const wrapper = mount(KeyValueEditor, {
      props: {
        modelValue: rows,
        stringOnly: true,
        validateKey: headerNameError,
        validateValue: headerValueError,
      },
    });
    const inputs = wrapper.findAll("input");
    expect(inputs[0].attributes("aria-invalid")).toBe("true");
    expect(inputs[2].attributes("aria-invalid")).toBe("true");
    expect(inputs[4].attributes("aria-invalid")).toBe("true");
    expect(inputs[5].attributes("aria-invalid")).toBe("true");
    expect(wrapper.text()).toContain("Duplicate key");
    expect(wrapper.text()).toContain("Invalid header");
  });

  it("supports number and boolean value types", async () => {
    const rows: KeyValueRow[] = [
      { id: "n", key: "count", type: "number", value: "not-a-number" },
      { id: "b", key: "flag", type: "boolean", value: true },
    ];
    const wrapper = mount(KeyValueEditor, { props: { modelValue: rows } });
    const inputs = wrapper.findAll("input");
    const numberInput = inputs.find((input) => input.attributes("type") === "number");
    expect(numberInput?.attributes("aria-invalid")).toBe("true");

    const typeSelects = wrapper.findAllComponents({ name: "Select" });
    expect(typeSelects.length).toBeGreaterThan(0);
    // change first row type from number to string via the Select component event
    typeSelects[0].vm.$emit("update:modelValue", "string");
    await flushPromises();
    const emitted = wrapper.emitted("update:modelValue")!.at(-1)![0] as KeyValueRow[];
    expect(emitted[0].type).toBe("string");
    expect(emitted[1].type).toBe("boolean");
  });
});

describe("AdvancedJsonField", () => {
  it("syncs form <-> JSON and blocks invalid JSON until fixed", async () => {
    const controller = createJsonField(timeoutsCodec, {
      connect_ms: 64000,
      extra: 1,
    });
    const wrapper = mount(AdvancedJsonField, {
      props: { controller, label: "Timeouts" },
      slots: {
        default: "<div class='form-slot'>form fields</div>",
      },
    });
    expect(wrapper.find(".form-slot").exists()).toBe(true);
    expect(wrapper.find("textarea").exists()).toBe(false);

    const toggle = wrapper.find("button");
    await toggle.trigger("click");
    expect(wrapper.find(".form-slot").exists()).toBe(false);
    const textarea = wrapper.find("textarea");
    expect(JSON.parse((textarea.element as HTMLTextAreaElement).value)).toEqual({
      connect_ms: 64000,
      extra: 1,
    });

    await textarea.setValue("{broken");
    await toggle.trigger("click");
    expect(wrapper.find("textarea").exists()).toBe(true);
    expect(textarea.attributes("aria-invalid")).toBe("true");
    expect(controller.mode).toBe("json");
    expect(wrapper.text()).toContain("Invalid JSON");

    await textarea.setValue(JSON.stringify({ connect_ms: 2000, custom: 2 }));
    await toggle.trigger("click");
    expect(wrapper.find(".form-slot").exists()).toBe(true);
    expect(controller.mode).toBe("form");
    expect(controller.form.connect_ms).toEqual("2000");
    expect(controller.serialize()).toEqual({ connect_ms: 2000, custom: 2 });
  });
});

describe("Configuration accordion", () => {
  it("keeps uncommitted tags while switching cards and allows closing the last card", async () => {
    const wrapper = mount(RoutingConfigFields, {
      props: { form: routingConfigCodec.parse({}) },
    });
    const triggers = wrapper.findAll("[data-config-trigger]");
    const expanded = () => triggers.map(trigger => trigger.attributes("aria-expanded"));
    expect(expanded()).toEqual(["false", "false", "false"]);

    await triggers[0].trigger("click");
    await wrapper.get("#routing-cfg-allowed_protocols").setValue("draft");
    await triggers[1].trigger("click");
    expect(expanded()).toEqual(["false", "true", "false"]);

    await triggers[0].trigger("click");
    expect(wrapper.get<HTMLInputElement>("#routing-cfg-allowed_protocols").element.value).toBe("draft");
    await triggers[0].trigger("click");
    expect(expanded()).toEqual(["false", "false", "false"]);
    wrapper.unmount();
  });
});
