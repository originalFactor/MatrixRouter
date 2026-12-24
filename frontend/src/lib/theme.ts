import { ref } from "vue";

const media = window.matchMedia("(prefers-color-scheme: dark)");

export const theme = ref<"dark" | "light">(media.matches ? "dark" : "light");

function applyTheme(): void {
  const dark = media.matches;
  document.documentElement.classList.toggle("dark", dark);
  theme.value = dark ? "dark" : "light";
}

media.addEventListener("change", applyTheme);
applyTheme();
