// Zero-dependency fake DOM + SVG-NS + window.qi harness for hermetic offline bun tests.
// Records every .innerHTML write in a ledger so tests can assert zero untrusted HTML writes.
import { readFileSync } from "node:fs";
import { join, dirname } from "node:path";

const UI_DIR = dirname(dirname(import.meta.path));

type ListenerEntry = {
  cb: (ev: any) => void;
  once: boolean;
};

class FakeStyle {
  private props = new Map<string, string>();

  setProperty(name: string, value: string): void {
    this.props.set(name, String(value));
  }
  getPropertyValue(name: string): string {
    return this.props.get(name) ?? "";
  }
  removeProperty(name: string): void {
    this.props.delete(name);
  }
  allProperties(): Record<string, string> {
    return Object.fromEntries(this.props.entries());
  }

  get cssText(): string {
    return Array.from(this.props.entries())
      .map(([k, v]) => `${k}:${v}`)
      .join(";");
  }
  set cssText(val: string) {
    this.props.clear();
    for (const part of String(val || "").split(";")) {
      const idx = part.indexOf(":");
      if (idx > 0) {
        this.props.set(part.slice(0, idx).trim(), part.slice(idx + 1).trim());
      }
    }
  }
}

function createStyleProxy(): any {
  const target = new FakeStyle();
  return new Proxy(target, {
    get(t, prop) {
      if (prop in t) {
        const v = (t as any)[prop];
        return typeof v === "function" ? v.bind(t) : v;
      }
      if (typeof prop === "string") {
        const cssName = prop.replace(/[A-Z]/g, (m) => `-${m.toLowerCase()}`);
        return t.getPropertyValue(cssName);
      }
      return undefined;
    },
    set(t, prop, value) {
      if (prop === "cssText") {
        t.cssText = String(value);
        return true;
      }
      if (typeof prop === "string") {
        const cssName = prop.replace(/[A-Z]/g, (m) => `-${m.toLowerCase()}`);
        t.setProperty(cssName, String(value));
        return true;
      }
      return false;
    },
  });
}

class FakeClassList {
  constructor(private el: FakeElement) {}
  private tokens(): string[] {
    return (this.el.className || "").trim().split(/\s+/).filter(Boolean);
  }
  add(...names: string[]): void {
    const set = new Set(this.tokens());
    for (const n of names) if (n) set.add(n);
    this.el.className = Array.from(set).join(" ");
  }
  remove(...names: string[]): void {
    const rm = new Set(names);
    this.el.className = this.tokens()
      .filter((t) => !rm.has(t))
      .join(" ");
  }
  contains(name: string): boolean {
    return this.tokens().includes(name);
  }
  toggle(name: string, force?: boolean): boolean {
    const has = this.contains(name);
    const shouldHave = force !== undefined ? Boolean(force) : !has;
    if (shouldHave) this.add(name);
    else this.remove(name);
    return shouldHave;
  }
}

export class FakeNode {
  parentNode: FakeNode | null = null;
  childNodes: FakeNode[] = [];
  ownerDocument: FakeDocument;

  constructor(ownerDocument: FakeDocument) {
    this.ownerDocument = ownerDocument;
  }

  get children(): FakeElement[] {
    return this.childNodes.filter((n): n is FakeElement => n instanceof FakeElement);
  }

  appendChild<T extends FakeNode>(node: T): T {
    if (node instanceof FakeDocumentFragment) {
      const moved = [...node.childNodes];
      node.childNodes = [];
      for (const c of moved) this.appendChild(c);
      return node;
    }
    if (node.parentNode) {
      const idx = node.parentNode.childNodes.indexOf(node);
      if (idx >= 0) node.parentNode.childNodes.splice(idx, 1);
    }
    node.parentNode = this;
    this.childNodes.push(node);
    return node;
  }

  append(...nodes: Array<FakeNode | string>): void {
    for (const n of nodes) {
      if (typeof n === "string") {
        this.appendChild(this.ownerDocument.createTextNode(n));
      } else {
        this.appendChild(n);
      }
    }
  }

  insertBefore<T extends FakeNode>(node: T, ref: FakeNode | null): T {
    if (!ref) return this.appendChild(node);
    if (node instanceof FakeDocumentFragment) {
      const moved = [...node.childNodes];
      node.childNodes = [];
      for (const c of moved) this.insertBefore(c, ref);
      return node;
    }
    if (node.parentNode) {
      const oldIdx = node.parentNode.childNodes.indexOf(node);
      if (oldIdx >= 0) node.parentNode.childNodes.splice(oldIdx, 1);
    }
    const idx = this.childNodes.indexOf(ref);
    node.parentNode = this;
    if (idx >= 0) this.childNodes.splice(idx, 0, node);
    else this.childNodes.push(node);
    return node;
  }

  replaceChild<T extends FakeNode>(newChild: FakeNode, oldChild: T): T {
    const idx = this.childNodes.indexOf(oldChild);
    if (idx >= 0) {
      if (newChild.parentNode) {
        const oldIdx = newChild.parentNode.childNodes.indexOf(newChild);
        if (oldIdx >= 0) newChild.parentNode.childNodes.splice(oldIdx, 1);
      }
      oldChild.parentNode = null;
      newChild.parentNode = this;
      this.childNodes.splice(idx, 1, newChild);
    }
    return oldChild;
  }

  remove(): void {
    if (!this.parentNode) return;
    const idx = this.parentNode.childNodes.indexOf(this);
    if (idx >= 0) this.parentNode.childNodes.splice(idx, 1);
    this.parentNode = null;
  }

  replaceWith(replacement: FakeNode | string): void {
    if (!this.parentNode) return;
    const node = typeof replacement === "string" ? this.ownerDocument.createTextNode(replacement) : replacement;
    this.parentNode.replaceChild(node, this);
  }

  get textContent(): string {
    return this.childNodes.map((c) => c.textContent).join("");
  }

  set textContent(val: string) {
    for (const c of this.childNodes) c.parentNode = null;
    this.childNodes = [];
    const s = String(val ?? "");
    if (s.length > 0) {
      this.appendChild(this.ownerDocument.createTextNode(s));
    }
  }
}

export class FakeTextNode extends FakeNode {
  data: string;
  constructor(ownerDocument: FakeDocument, text: string) {
    super(ownerDocument);
    this.data = String(text ?? "");
  }
  get textContent(): string {
    return this.data;
  }
  set textContent(val: string) {
    this.data = String(val ?? "");
  }
}

export class FakeDocumentFragment extends FakeNode {}

export class FakeElement extends FakeNode {
  readonly tagName: string;
  readonly namespaceURI: string;
  readonly attrs = new Map<string, string>();
  readonly dataset: Record<string, string>;
  readonly style: any = createStyleProxy();
  readonly classList: FakeClassList;
  private listeners = new Map<string, ListenerEntry[]>();

  value = "";
  checked = false;
  disabled = false;
  selected = false;
  open = false;
  draggable = false;
  scrollTop = 0;
  scrollHeight = 100;
  focused = false;
  selectedAll = false;
  maxLength = -1;

  onclick: ((ev: any) => void) | null = null;
  onauxclick: ((ev: any) => void) | null = null;
  oncontextmenu: ((ev: any) => void) | null = null;
  onmouseenter: ((ev: any) => void) | null = null;
  oninput: ((ev: any) => void) | null = null;
  onchange: ((ev: any) => void) | null = null;
  onmousedown: ((ev: any) => void) | null = null;
  ondragstart: ((ev: any) => void) | null = null;
  ondragend: ((ev: any) => void) | null = null;
  ondragover: ((ev: any) => void) | null = null;
  ondragleave: ((ev: any) => void) | null = null;
  ondrop: ((ev: any) => void) | null = null;

  constructor(ownerDocument: FakeDocument, tagName: string, namespaceURI = "http://www.w3.org/1999/xhtml") {
    super(ownerDocument);
    this.tagName = namespaceURI === "http://www.w3.org/2000/svg" ? tagName : tagName.toUpperCase();
    this.namespaceURI = namespaceURI;
    this.classList = new FakeClassList(this);
    this.dataset = new Proxy(
      {},
      {
        get: (_t, key) => {
          if (typeof key !== "string") return undefined;
          const attr = "data-" + key.replace(/[A-Z]/g, (m) => `-${m.toLowerCase()}`);
          return this.attrs.get(attr);
        },
        set: (_t, key, value) => {
          if (typeof key !== "string") return false;
          const attr = "data-" + key.replace(/[A-Z]/g, (m) => `-${m.toLowerCase()}`);
          this.attrs.set(attr, String(value));
          return true;
        },
      }
    );
  }

  get id(): string {
    return this.attrs.get("id") ?? "";
  }
  set id(v: string) {
    this.attrs.set("id", String(v));
  }

  get className(): string {
    return this.attrs.get("class") ?? "";
  }
  set className(v: string) {
    this.attrs.set("class", String(v));
  }

  get title(): string {
    return this.attrs.get("title") ?? "";
  }
  set title(v: string) {
    this.attrs.set("title", String(v));
  }

  get src(): string {
    return this.attrs.get("src") ?? "";
  }
  set src(v: string) {
    this.attrs.set("src", String(v));
  }

  get alt(): string {
    return this.attrs.get("alt") ?? "";
  }
  set alt(v: string) {
    this.attrs.set("alt", String(v));
  }

  get type(): string {
    return this.attrs.get("type") ?? "";
  }
  set type(v: string) {
    this.attrs.set("type", String(v));
  }

  get placeholder(): string {
    return this.attrs.get("placeholder") ?? "";
  }
  set placeholder(v: string) {
    this.attrs.set("placeholder", String(v));
  }

  get min(): string {
    return this.attrs.get("min") ?? "";
  }
  set min(v: string) {
    this.attrs.set("min", String(v));
  }

  get max(): string {
    return this.attrs.get("max") ?? "";
  }
  set max(v: string) {
    this.attrs.set("max", String(v));
  }

  get innerHTML(): string {
    return this.textContent;
  }
  set innerHTML(val: string) {
    this.ownerDocument.innerHtmlWrites.push({ tag: this.tagName, id: this.id, html: String(val) });
    this.textContent = "";
  }

  setAttribute(name: string, value: string): void {
    const key = String(name);
    const val = String(value);
    this.attrs.set(key, val);
    if (key === "value") this.value = val;
    if (key === "checked") this.checked = true;
  }

  getAttribute(name: string): string | null {
    return this.attrs.has(name) ? this.attrs.get(name)! : null;
  }

  hasAttribute(name: string): boolean {
    return this.attrs.has(name);
  }

  addEventListener(type: string, cb: (ev: any) => void, opts?: { once?: boolean } | boolean): void {
    const list = this.listeners.get(type) ?? [];
    list.push({ cb, once: typeof opts === "object" ? Boolean(opts?.once) : false });
    this.listeners.set(type, list);
  }

  removeEventListener(type: string, cb: (ev: any) => void): void {
    const list = this.listeners.get(type);
    if (!list) return;
    this.listeners.set(
      type,
      list.filter((entry) => entry.cb !== cb)
    );
  }

  dispatchEvent(ev: any): boolean {
    const event = {
      type: ev?.type ?? "",
      target: ev?.target ?? this,
      currentTarget: this,
      preventDefault() {
        this.defaultPrevented = true;
      },
      stopPropagation() {
        this.propagationStopped = true;
      },
      defaultPrevented: false,
      propagationStopped: false,
      ...ev,
    };
    const propHandler = (this as any)[`on${event.type}`];
    if (typeof propHandler === "function") {
      propHandler(event);
    }
    const list = [...(this.listeners.get(event.type) ?? [])];
    for (const entry of list) {
      if (entry.once) this.removeEventListener(event.type, entry.cb);
      entry.cb(event);
    }
    return !event.defaultPrevented;
  }

  focus(): void {
    this.focused = true;
  }
  select(): void {
    this.selectedAll = true;
  }
  scrollIntoView(_opts?: any): void {}
  getBoundingClientRect(): DOMRect {
    return {
      x: 20,
      y: 40,
      width: 180,
      height: 32,
      top: 40,
      left: 20,
      right: 200,
      bottom: 72,
      toJSON: () => ({}),
    } as DOMRect;
  }

  matches(selector: string): boolean {
    const sel = selector.trim();
    if (!sel) return false;
    if (sel.startsWith("#")) return this.id === sel.slice(1);
    if (sel.startsWith(".")) return this.classList.contains(sel.slice(1));
    const attrMatch = /^\[([a-zA-Z0-9_-]+)(?:="([^"]*)")?\]$/.exec(sel);
    if (attrMatch) {
      const [, attr, expected] = attrMatch;
      if (!this.attrs.has(attr)) return false;
      return expected === undefined ? true : this.attrs.get(attr) === expected;
    }
    return this.tagName.toLowerCase() === sel.toLowerCase();
  }

  closest(selector: string): FakeElement | null {
    let cur: FakeNode | null = this;
    while (cur) {
      if (cur instanceof FakeElement && cur.matches(selector)) return cur;
      cur = cur.parentNode;
    }
    return null;
  }

  querySelectorAll(selector: string): FakeElement[] {
    const out: FakeElement[] = [];
    const walk = (node: FakeNode) => {
      for (const child of node.childNodes) {
        if (child instanceof FakeElement) {
          if (child.matches(selector)) out.push(child);
          walk(child);
        }
      }
    };
    walk(this);
    return out;
  }

  querySelector(selector: string): FakeElement | null {
    return this.querySelectorAll(selector)[0] ?? null;
  }
}

export class FakeDocument {
  readonly documentElement: FakeElement;
  readonly body: FakeElement;
  readonly innerHtmlWrites: Array<{ tag: string; id: string; html: string }> = [];
  private listeners = new Map<string, ListenerEntry[]>();

  constructor() {
    this.documentElement = new FakeElement(this, "html");
    this.body = new FakeElement(this, "body");
    this.documentElement.appendChild(this.body);
  }

  createElement(tag: string): FakeElement {
    return new FakeElement(this, tag);
  }

  createElementNS(ns: string, tag: string): FakeElement {
    return new FakeElement(this, tag, ns);
  }

  createTextNode(text: string): FakeTextNode {
    return new FakeTextNode(this, text);
  }

  createDocumentFragment(): FakeDocumentFragment {
    return new FakeDocumentFragment(this);
  }

  getElementById(id: string): FakeElement | null {
    return this.documentElement.querySelector(`#${id}`);
  }

  querySelector(selector: string): FakeElement | null {
    return this.documentElement.querySelector(selector);
  }

  querySelectorAll(selector: string): FakeElement[] {
    return this.documentElement.querySelectorAll(selector);
  }

  addEventListener(type: string, cb: (ev: any) => void, opts?: { once?: boolean } | boolean): void {
    const list = this.listeners.get(type) ?? [];
    list.push({ cb, once: typeof opts === "object" ? Boolean(opts?.once) : false });
    this.listeners.set(type, list);
  }

  removeEventListener(type: string, cb: (ev: any) => void): void {
    const list = this.listeners.get(type);
    if (!list) return;
    this.listeners.set(
      type,
      list.filter((e) => e.cb !== cb)
    );
  }

  dispatchEvent(ev: any): boolean {
    const event = {
      type: ev?.type ?? "",
      target: ev?.target ?? this.body,
      preventDefault() {
        this.defaultPrevented = true;
      },
      stopPropagation() {
        this.propagationStopped = true;
      },
      defaultPrevented: false,
      propagationStopped: false,
      ...ev,
    };
    const list = [...(this.listeners.get(event.type) ?? [])];
    for (const entry of list) {
      if (entry.once) this.removeEventListener(event.type, entry.cb);
      entry.cb(event);
    }
    return !event.defaultPrevented;
  }
}

export interface InvokeCall {
  method: string;
  params?: Record<string, any>;
}

export interface TestHarness {
  doc: FakeDocument;
  win: any;
  invokes: InvokeCall[];
  emit(eventName: string, payload: any): void;
  setInvokeHandler(fn: (method: string, params?: Record<string, any>) => any): void;
  allElements(): FakeElement[];
  cleanup(): void;
}

const VOID_TAGS = new Set(["input", "img", "meta", "link", "br", "hr"]);

// Loads real <body> skeleton from omarchy/ui/<page>/<page>.html so test DOM IDs/classes/data-* never drift.
function populateBodyFromPageHtml(doc: FakeDocument, pageName: string): void {
  const htmlPath = join(UI_DIR, pageName, `${pageName}.html`);
  const raw = readFileSync(htmlPath, "utf8");
  const bodyMatch = /<body>([\s\S]*?)<\/body>/i.exec(raw);
  if (!bodyMatch) throw new Error(`Missing <body> in ${htmlPath}`);
  const bodyHtml = bodyMatch[1].replace(/<script[\s\S]*?<\/script>/gi, "");

  const stack: FakeElement[] = [doc.body];
  const tokenRe = /<(\/)?([a-zA-Z][a-zA-Z0-9-]*)([^>]*)>|([^<]+)/g;
  let m: RegExpExecArray | null;
  while ((m = tokenRe.exec(bodyHtml)) !== null) {
    const [, closing, tagRaw, attrStr, textChunk] = m;
    const parent = stack[stack.length - 1];
    if (textChunk !== undefined) {
      const trimmed = textChunk.trim();
      if (trimmed) parent.appendChild(doc.createTextNode(trimmed));
      continue;
    }
    const tag = tagRaw.toLowerCase();
    if (closing) {
      if (stack.length > 1) stack.pop();
      continue;
    }
    const selfClosing = attrStr.trimEnd().endsWith("/") || VOID_TAGS.has(tag);
    const el = doc.createElement(tag);
    const attrRe = /([a-zA-Z0-9_-]+)(?:="([^"]*)")?/g;
    let am: RegExpExecArray | null;
    while ((am = attrRe.exec(attrStr)) !== null) {
      const [, attrName, attrVal] = am;
      if (attrName === "/") continue;
      el.setAttribute(attrName, attrVal ?? "");
    }
    parent.appendChild(el);
    if (!selfClosing) stack.push(el);
  }
}

export function createTestHarness(pageName: string, opts: { hash?: string; pathname?: string } = {}): TestHarness {
  const doc = new FakeDocument();
  populateBodyFromPageHtml(doc, pageName);

  const invokes: InvokeCall[] = [];
  const qiListeners = new Map<string, Set<(data: any) => void>>();
  let invokeHandler: (method: string, params?: Record<string, any>) => any = () => null;

  const winListeners = new Map<string, ListenerEntry[]>();
  const activeTimeouts = new Set<ReturnType<typeof setTimeout>>();
  const activeIntervals = new Set<ReturnType<typeof setInterval>>();

  const realSetTimeout = globalThis.setTimeout;
  const realClearTimeout = globalThis.clearTimeout;
  const realSetInterval = globalThis.setInterval;
  const realClearInterval = globalThis.clearInterval;

  const trackedSetTimeout = ((fn: (...a: any[]) => void, ms?: number, ...args: any[]) => {
    const id = realSetTimeout(() => {
      activeTimeouts.delete(id);
      fn(...args);
    }, ms);
    activeTimeouts.add(id);
    return id;
  }) as typeof setTimeout;

  const trackedClearTimeout = ((id: any) => {
    activeTimeouts.delete(id);
    realClearTimeout(id);
  }) as typeof clearTimeout;

  const trackedSetInterval = ((fn: (...a: any[]) => void, ms?: number, ...args: any[]) => {
    const id = realSetInterval(fn, ms, ...args);
    activeIntervals.add(id);
    return id;
  }) as typeof setInterval;

  const trackedClearInterval = ((id: any) => {
    activeIntervals.delete(id);
    realClearInterval(id);
  }) as typeof clearInterval;

  const fakeLocation = {
    pathname: opts.pathname ?? `/ui/${pageName}.html`,
    hash: opts.hash ?? "",
  };

  const win: any = {
    innerWidth: 1280,
    innerHeight: 800,
    location: fakeLocation,
    setTimeout: trackedSetTimeout,
    clearTimeout: trackedClearTimeout,
    setInterval: trackedSetInterval,
    clearInterval: trackedClearInterval,
    addEventListener(type: string, cb: (ev: any) => void, o?: { once?: boolean } | boolean) {
      const list = winListeners.get(type) ?? [];
      list.push({ cb, once: typeof o === "object" ? Boolean(o?.once) : false });
      winListeners.set(type, list);
    },
    removeEventListener(type: string, cb: (ev: any) => void) {
      const list = winListeners.get(type);
      if (!list) return;
      winListeners.set(
        type,
        list.filter((e) => e.cb !== cb)
      );
    },
    dispatchEvent(ev: any) {
      const list = [...(winListeners.get(ev?.type ?? "") ?? [])];
      for (const entry of list) {
        if (entry.once) win.removeEventListener(ev.type, entry.cb);
        entry.cb(ev);
      }
      return true;
    },
    qi: {
      invoke(method: string, params?: Record<string, any>) {
        invokes.push({ method, params });
        try {
          return Promise.resolve(invokeHandler(method, params));
        } catch (err) {
          return Promise.reject(err);
        }
      },
      on(eventName: string, cb: (data: any) => void) {
        if (!qiListeners.has(eventName)) qiListeners.set(eventName, new Set());
        qiListeners.get(eventName)!.add(cb);
        return () => {
          qiListeners.get(eventName)?.delete(cb);
        };
      },
    },
  };

  const prevGlobals = {
    document: (globalThis as any).document,
    window: (globalThis as any).window,
    location: (globalThis as any).location,
    Element: (globalThis as any).Element,
    setTimeout: globalThis.setTimeout,
    clearTimeout: globalThis.clearTimeout,
    setInterval: globalThis.setInterval,
    clearInterval: globalThis.clearInterval,
  };

  (globalThis as any).document = doc;
  (globalThis as any).window = win;
  (globalThis as any).location = fakeLocation;
  (globalThis as any).Element = FakeElement;
  globalThis.setTimeout = trackedSetTimeout;
  globalThis.clearTimeout = trackedClearTimeout;
  globalThis.setInterval = trackedSetInterval;
  globalThis.clearInterval = trackedClearInterval;

  return {
    doc,
    win,
    invokes,
    emit(eventName: string, payload: any) {
      const set = qiListeners.get(eventName);
      if (!set) return;
      for (const cb of [...set]) cb(payload);
    },
    setInvokeHandler(fn) {
      invokeHandler = fn;
    },
    allElements() {
      const out: FakeElement[] = [];
      const walk = (n: FakeNode) => {
        for (const c of n.childNodes) {
          if (c instanceof FakeElement) {
            out.push(c);
            walk(c);
          }
        }
      };
      walk(doc.documentElement);
      return out;
    },
    cleanup() {
      for (const id of activeTimeouts) realClearTimeout(id);
      activeTimeouts.clear();
      for (const id of activeIntervals) realClearInterval(id);
      activeIntervals.clear();
      (globalThis as any).document = prevGlobals.document;
      (globalThis as any).window = prevGlobals.window;
      (globalThis as any).location = prevGlobals.location;
      (globalThis as any).Element = prevGlobals.Element;
      globalThis.setTimeout = prevGlobals.setTimeout;
      globalThis.clearTimeout = prevGlobals.clearTimeout;
      globalThis.setInterval = prevGlobals.setInterval;
      globalThis.clearInterval = prevGlobals.clearInterval;
    },
  };
}

export async function flushMicrotasks(ticks = 6): Promise<void> {
  for (let i = 0; i < ticks; i++) {
    await Promise.resolve();
  }
}
