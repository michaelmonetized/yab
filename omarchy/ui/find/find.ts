import { applyTheme, invoke, onEvent } from "../shared/bridge";
import { Icons } from "../shared/icons";

const input = document.getElementById("q") as HTMLInputElement;
const countEl = document.getElementById("count")!;
const prevBtn = document.getElementById("prev")!;
const nextBtn = document.getElementById("next")!;
const closeBtn = document.getElementById("close")!;

prevBtn.innerHTML = Icons.back(14);
nextBtn.innerHTML = Icons.forward(14);
closeBtn.innerHTML = Icons.close(14);

function search(forward: boolean, next: boolean) {
  invoke("find.query", { text: input.value, forward, next });
}

input.addEventListener("input", () => {
  if (!input.value) countEl.textContent = "";
  search(true, false);
});
input.addEventListener("keydown", (e) => {
  if (e.key === "Escape") { e.preventDefault(); invoke("find.close"); }
  else if (e.key === "Enter") { e.preventDefault(); search(!e.shiftKey, true); }
});
prevBtn.onclick = () => search(false, true);
nextBtn.onclick = () => search(true, true);
closeBtn.onclick = () => invoke("find.close");

async function init() {
  const theme = await invoke("theme.get");
  if (theme) applyTheme(theme);
  onEvent("theme", (t) => applyTheme(t));
  onEvent("open", () => { input.focus(); input.select(); });
  onEvent<{ count: number; active: number }>("result", (r) => {
    countEl.textContent = input.value ? (r.count > 0 ? `${r.active}/${r.count}` : "0/0") : "";
  });
}

init();
