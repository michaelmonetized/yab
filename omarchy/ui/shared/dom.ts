// Pure DOM construction helpers for privileged qi:// WebUI surfaces (zero innerHTML).
import { createSvgIcon, IconName } from "./icons";
import {
  asText,
  parseMarkdownBlocks,
  sanitizeImageUrl,
  tokenizeCodeHint,
  tokenizeInlineMd,
} from "./sanitize";

export function clearChildren(el: Element): void {
  el.textContent = "";
}

export function setIcon(el: Element, name: IconName, size?: number): void {
  el.textContent = "";
  el.appendChild(createSvgIcon(name, size, el.ownerDocument || document));
}

export function setIconLabel(el: Element, name: IconName, size: number, label: string): void {
  const doc = el.ownerDocument || document;
  el.textContent = "";
  el.appendChild(createSvgIcon(name, size, doc));
  const span = doc.createElement("span");
  span.textContent = label;
  el.appendChild(span);
}

export function el<K extends keyof HTMLElementTagNameMap>(
  tag: K,
  className?: string,
  text?: string,
  doc: Document = document
): HTMLElementTagNameMap[K] {
  const node = doc.createElement(tag);
  if (className) node.className = className;
  if (text !== undefined) node.textContent = text;
  return node;
}

export function safeClosest(target: EventTarget | null, selector: string): Element | null {
  if (!target || typeof (target as Element).closest !== "function") return null;
  return (target as Element).closest(selector);
}

function makeFallbackNode(
  letter: string,
  fallbackClass: string | undefined,
  wrapPlainSpan: boolean,
  doc: Document
): Node {
  const text = asText(letter, "Q");
  if (fallbackClass) {
    const span = doc.createElement("span");
    span.className = fallbackClass;
    span.textContent = text;
    return span;
  }
  if (wrapPlainSpan) {
    const span = doc.createElement("span");
    span.textContent = text;
    return span;
  }
  return doc.createTextNode(text);
}

// Builds a safe <img> (strictly validated via sanitizeImageUrl) with a DOM error listener
// attached BEFORE img.src is set, falling back to a text node or styled <span> on load failure.
// Zero inline event handler attributes, zero raw HTML interpolation.
export function createSafeIconImg(
  src: string,
  fallbackLetter: string,
  opts: {
    fallbackClass?: string;
    wrapPlainSpan?: boolean;
    errorUsesTextNode?: boolean;
    doc?: Document;
  } = {}
): Node {
  const doc = opts.doc || document;
  const safeSrc = sanitizeImageUrl(src);
  if (!safeSrc) {
    return makeFallbackNode(fallbackLetter, opts.fallbackClass, Boolean(opts.wrapPlainSpan), doc);
  }
  const img = doc.createElement("img");
  img.alt = "";
  img.addEventListener(
    "error",
    () => {
      const replacement = makeFallbackNode(
        fallbackLetter,
        opts.fallbackClass,
        opts.errorUsesTextNode ? false : Boolean(opts.wrapPlainSpan),
        doc
      );
      if (typeof img.replaceWith === "function") {
        img.replaceWith(replacement);
      } else if (img.parentNode) {
        img.parentNode.replaceChild(replacement, img);
      }
    },
    { once: true }
  );
  img.src = safeSrc;
  return img;
}

export function renderCodeHintInto(container: Element, raw: unknown): void {
  const doc = container.ownerDocument || document;
  container.textContent = "";
  for (const tok of tokenizeCodeHint(raw)) {
    if (tok.kind === "code") {
      const code = doc.createElement("code");
      code.textContent = tok.text;
      container.appendChild(code);
    } else {
      container.appendChild(doc.createTextNode(tok.text));
    }
  }
}

function appendInlineMd(parent: Element, raw: string, doc: Document): void {
  for (const tok of tokenizeInlineMd(raw)) {
    if (tok.kind === "text") {
      parent.appendChild(doc.createTextNode(tok.text));
    } else {
      const node = doc.createElement(tok.kind);
      node.textContent = tok.text;
      parent.appendChild(node);
    }
  }
}

export function renderMarkdownInto(container: Element, raw: unknown): void {
  const doc = container.ownerDocument || document;
  container.textContent = "";
  for (const block of parseMarkdownBlocks(raw)) {
    if (block.kind === "code") {
      const pre = doc.createElement("pre");
      const code = doc.createElement("code");
      code.textContent = block.text;
      pre.appendChild(code);
      container.appendChild(pre);
    } else if (block.kind === "heading") {
      const h = doc.createElement(`h${block.level}` as "h1" | "h2" | "h3");
      appendInlineMd(h, block.text, doc);
      container.appendChild(h);
    } else if (block.kind === "ul" || block.kind === "ol") {
      const list = doc.createElement(block.kind);
      for (const item of block.items) {
        const li = doc.createElement("li");
        appendInlineMd(li, item, doc);
        list.appendChild(li);
      }
      container.appendChild(list);
    } else {
      const p = doc.createElement("p");
      appendInlineMd(p, block.text, doc);
      container.appendChild(p);
    }
  }
}
