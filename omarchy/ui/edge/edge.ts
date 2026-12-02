import { applyTheme, invoke, onEvent } from "../shared/bridge";

let timer: number | null = null;

function trigger() {
  if (timer) return;
  timer = window.setTimeout(() => {
    timer = null;
    invoke("sidebar.peek", { open: true });
  }, 25);
}

function cancel() {
  if (timer) { clearTimeout(timer); timer = null; }
}

window.addEventListener("pointerenter", trigger);
window.addEventListener("mouseenter", trigger);
window.addEventListener("mousemove", trigger);
document.addEventListener("mouseleave", cancel);
document.addEventListener("click", () => {
  cancel();
  invoke("sidebar.peek", { open: true });
});

async function init() {
  const theme = await invoke("theme.get");
  if (theme) applyTheme(theme);
  onEvent("theme", (t) => applyTheme(t));
}

init();
