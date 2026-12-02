import { applyTheme, invoke, onEvent } from "../shared/bridge";
import { Icons } from "../shared/icons";

interface PeekState {
  open: boolean;
  url: string;
  title: string;
  host: string;
  loading: boolean;
  can_back: boolean;
  can_fwd: boolean;
}

const btnBack = document.getElementById("btn-back") as HTMLButtonElement;
const btnFwd = document.getElementById("btn-fwd") as HTMLButtonElement;
const btnReload = document.getElementById("btn-reload") as HTMLButtonElement;
const btnCopy = document.getElementById("btn-copy") as HTMLButtonElement;
const btnSplit = document.getElementById("btn-split") as HTMLButtonElement;
const btnExpand = document.getElementById("btn-expand") as HTMLButtonElement;
const btnClose = document.getElementById("btn-close") as HTMLButtonElement;
const titleEl = document.getElementById("title")!;
const hostEl = document.getElementById("host")!;

btnBack.innerHTML = Icons.back(14);
btnFwd.innerHTML = Icons.forward(14);
btnReload.innerHTML = Icons.reload(13);
btnCopy.innerHTML = `${Icons.copy(13)}<span>Copy</span>`;
btnSplit.innerHTML = `${Icons.split(13)}<span>Split</span>`;
btnExpand.innerHTML = `${Icons.expand(13)}<span>Open as Tab</span>`;
btnClose.innerHTML = Icons.close(14);

btnBack.onclick = () => invoke("peek.back");
btnFwd.onclick = () => invoke("peek.forward");
btnReload.onclick = () => invoke("peek.reload");
btnCopy.onclick = () => {
  invoke("peek.copyUrl");
  btnCopy.innerHTML = `${Icons.check(13)}<span>Copied</span>`;
  setTimeout(() => { btnCopy.innerHTML = `${Icons.copy(13)}<span>Copy</span>`; }, 1100);
};
btnSplit.onclick = () => invoke("peek.openInSplit");
btnExpand.onclick = () => invoke("peek.expandToTab");
btnClose.onclick = () => invoke("peek.close");

function update(s: PeekState) {
  titleEl.textContent = s.title || s.host || "Peek";
  hostEl.textContent = s.host ? `· ${s.host}` : "";
  btnBack.disabled = !s.can_back;
  btnFwd.disabled = !s.can_fwd;
  btnReload.innerHTML = s.loading ? `<span class="spinner"></span>` : Icons.reload(13);
}

async function init() {
  const theme = await invoke("theme.get");
  if (theme) applyTheme(theme);
  onEvent("theme", (t) => applyTheme(t));
  onEvent<PeekState>("peek", (s) => update(s));
}

init();
