// Crisp 15px/16px stroke SVG icons (inline, zero external requests, zero innerHTML).
import { clampFiniteInt, escapeAttr } from "./sanitize";

export const SVG_NS = "http://www.w3.org/2000/svg";

export interface SvgPrimitive {
  tag: "path" | "rect" | "circle" | "line" | "polyline";
  attrs: Record<string, string>;
}

interface IconDef {
  defaultSize: number;
  shapes: readonly SvgPrimitive[];
}

const ICON_DEFS = {
  sidebar: {
    defaultSize: 15,
    shapes: [
      { tag: "rect", attrs: { x: "3", y: "3", width: "18", height: "18", rx: "2" } },
      { tag: "path", attrs: { d: "M9 3v18" } },
    ],
  },
  back: {
    defaultSize: 15,
    shapes: [{ tag: "path", attrs: { d: "m15 18-6-6 6-6" } }],
  },
  forward: {
    defaultSize: 15,
    shapes: [{ tag: "path", attrs: { d: "m9 18 6-6-6-6" } }],
  },
  reload: {
    defaultSize: 14,
    shapes: [
      { tag: "path", attrs: { d: "M21 12a9 9 0 1 1-9-9c2.52 0 4.93 1 6.74 2.74L21 8" } },
      { tag: "path", attrs: { d: "M21 3v5h-5" } },
    ],
  },
  close: {
    defaultSize: 14,
    shapes: [
      { tag: "path", attrs: { d: "M18 6 6 18" } },
      { tag: "path", attrs: { d: "m6 6 12 12" } },
    ],
  },
  plus: {
    defaultSize: 15,
    shapes: [
      { tag: "path", attrs: { d: "M12 5v14" } },
      { tag: "path", attrs: { d: "M5 12h14" } },
    ],
  },
  copy: {
    defaultSize: 14,
    shapes: [
      { tag: "rect", attrs: { x: "9", y: "9", width: "13", height: "13", rx: "2" } },
      { tag: "path", attrs: { d: "M5 15H4a2 2 0 0 1-2-2V4a2 2 0 0 1 2-2h9a2 2 0 0 1 2 2v1" } },
    ],
  },
  check: {
    defaultSize: 14,
    shapes: [{ tag: "path", attrs: { d: "M20 6 9 17l-5-5" } }],
  },
  shield: {
    defaultSize: 14,
    shapes: [{ tag: "path", attrs: { d: "M12 22s8-4 8-10V5l-8-3-8 3v7c0 6 8 10 8 10z" } }],
  },
  puzzle: {
    defaultSize: 14,
    shapes: [
      {
        tag: "path",
        attrs: {
          d: "M19.439 7.85c-.049.322.059.648.289.878l1.568 1.568c.47.47.706 1.087.706 1.704s-.235 1.233-.706 1.704l-1.611 1.611a.98.98 0 0 1-.837.276c-.47-.07-.802-.48-.968-.925a2.501 2.501 0 1 0-3.214 3.214c.446.166.855.497.925.968a.979.979 0 0 1-.276.837l-1.61 1.61a2.404 2.404 0 0 1-1.705.707 2.402 2.402 0 0 1-1.704-.706l-1.568-1.568a1.026 1.026 0 0 0-.877-.29c-.493.074-.84.504-1.02.968a2.5 2.5 0 1 1-3.237-3.237c.464-.18.894-.527.967-1.02a1.026 1.026 0 0 0-.289-.877l-1.568-1.568A2.402 2.402 0 0 1 1.998 12c0-.617.236-1.234.706-1.704L4.23 8.77c.24-.24.581-.353.917-.303.515.077.877.528 1.073 1.01a2.5 2.5 0 1 0 3.259-3.259c-.482-.196-.933-.558-1.01-1.073-.05-.336.062-.676.303-.917l1.525-1.525A2.402 2.402 0 0 1 12 1.998c.617 0 1.234.236 1.704.706l1.568 1.568c.23.23.556.338.877.29.493-.074.84-.504 1.02-.968a2.5 2.5 0 1 1 3.237 3.237c-.464.18-.894.527-.967 1.02Z",
        },
      },
    ],
  },
  folder: {
    defaultSize: 14,
    shapes: [
      {
        tag: "path",
        attrs: {
          d: "M20 20a2 2 0 0 0 2-2V8a2 2 0 0 0-2-2h-7.9a2 2 0 0 1-1.69-.9L9.6 3.9A2 2 0 0 0 7.93 3H4a2 2 0 0 0-2 2v13a2 2 0 0 0 2 2Z",
        },
      },
    ],
  },
  folderOpen: {
    defaultSize: 14,
    shapes: [
      {
        tag: "path",
        attrs: {
          d: "m6 14 1.5-2.9A2 2 0 0 1 9.24 10H20a2 2 0 0 1 1.94 2.5l-1.54 6a2 2 0 0 1-1.95 1.5H4a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2h3.9a2 2 0 0 1 1.69.9l.81 1.2a2 2 0 0 0 1.67.9H18a2 2 0 0 1 2 2v2",
        },
      },
    ],
  },
  chevronRight: {
    defaultSize: 13,
    shapes: [{ tag: "path", attrs: { d: "m9 18 6-6-6-6" } }],
  },
  chevronDown: {
    defaultSize: 13,
    shapes: [{ tag: "path", attrs: { d: "m6 9 6 6 6-6" } }],
  },
  split: {
    defaultSize: 14,
    shapes: [
      { tag: "rect", attrs: { x: "3", y: "3", width: "18", height: "18", rx: "2" } },
      { tag: "path", attrs: { d: "M12 3v18" } },
    ],
  },
  expand: {
    defaultSize: 14,
    shapes: [
      { tag: "path", attrs: { d: "M15 3h6v6" } },
      { tag: "path", attrs: { d: "M9 21H3v-6" } },
      { tag: "path", attrs: { d: "M21 3l-7 7" } },
      { tag: "path", attrs: { d: "M3 21l7-7" } },
    ],
  },
  pin: {
    defaultSize: 13,
    shapes: [
      { tag: "path", attrs: { d: "M12 17v5" } },
      {
        tag: "path",
        attrs: {
          d: "M9 10.76a2 2 0 0 1-1.11 1.79l-1.78.9A2 2 0 0 0 5 15.24V16a1 1 0 0 0 1 1h12a1 1 0 0 0 1-1v-.76a2 2 0 0 0-1.11-1.79l-1.78-.9A2 2 0 0 1 15 10.76V7a1 1 0 0 1 1-1 2 2 0 0 0 0-4H8a2 2 0 0 0 0 4 1 1 0 0 1 1 1z",
        },
      },
    ],
  },
  mute: {
    defaultSize: 13,
    shapes: [
      { tag: "path", attrs: { d: "M11 5 6 9H2v6h4l5 4V5Z" } },
      { tag: "line", attrs: { x1: "22", y1: "9", x2: "16", y2: "15" } },
      { tag: "line", attrs: { x1: "16", y1: "9", x2: "22", y2: "15" } },
    ],
  },
  download: {
    defaultSize: 15,
    shapes: [
      { tag: "path", attrs: { d: "M21 15v4a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2v-4" } },
      { tag: "polyline", attrs: { points: "7 10 12 15 17 10" } },
      { tag: "line", attrs: { x1: "12", y1: "15", x2: "12", y2: "3" } },
    ],
  },
  settings: {
    defaultSize: 15,
    shapes: [
      { tag: "circle", attrs: { cx: "12", cy: "12", r: "3" } },
      {
        tag: "path",
        attrs: {
          d: "M19.4 15a1.65 1.65 0 0 0 .33 1.82l.06.06a2 2 0 0 1-2.83 2.83l-.06-.06a1.65 1.65 0 0 0-1.82-.33 1.65 1.65 0 0 0-1 1.51V21a2 2 0 0 1-4 0v-.09A1.65 1.65 0 0 0 9 19.4a1.65 1.65 0 0 0-1.82.33l-.06.06a2 2 0 0 1-2.83-2.83l.06-.06a1.65 1.65 0 0 0 .33-1.82 1.65 1.65 0 0 0-1.51-1H3a2 2 0 0 1 0-4h.09A1.65 1.65 0 0 0 4.6 9a1.65 1.65 0 0 0-.33-1.82l-.06-.06a2 2 0 0 1 2.83-2.83l.06.06a1.65 1.65 0 0 0 1.82.33H9a1.65 1.65 0 0 0 1-1.51V3a2 2 0 0 1 4 0v.09a1.65 1.65 0 0 0 1 1.51 1.65 1.65 0 0 0 1.82-.33l.06-.06a2 2 0 0 1 2.83 2.83l-.06.06a1.65 1.65 0 0 0-.33 1.82V9a1.65 1.65 0 0 0 1.51 1H21a2 2 0 0 1 0 4h-.09a1.65 1.65 0 0 0-1.51 1z",
        },
      },
    ],
  },
  sparkle: {
    defaultSize: 15,
    shapes: [
      {
        tag: "path",
        attrs: {
          d: "M9.937 15.5A2 2 0 0 0 8.5 14.063l-6.135-1.582a.5.5 0 0 1 0-.962L8.5 9.936A2 2 0 0 0 9.937 8.5l1.582-6.135a.5.5 0 0 1 .963 0L14.063 8.5A2 2 0 0 0 15.5 9.937l6.135 1.581a.5.5 0 0 1 0 .964L15.5 14.063a2 2 0 0 0-1.437 1.437l-1.582 6.135a.5.5 0 0 1-.963 0z",
        },
      },
    ],
  },
  user: {
    defaultSize: 15,
    shapes: [
      { tag: "path", attrs: { d: "M19 21v-2a4 4 0 0 0-4-4H9a4 4 0 0 0-4 4v2" } },
      { tag: "circle", attrs: { cx: "12", cy: "7", r: "4" } },
    ],
  },
  dots: {
    defaultSize: 14,
    shapes: [
      { tag: "circle", attrs: { cx: "12", cy: "12", r: "1" } },
      { tag: "circle", attrs: { cx: "19", cy: "12", r: "1" } },
      { tag: "circle", attrs: { cx: "5", cy: "12", r: "1" } },
    ],
  },
  search: {
    defaultSize: 15,
    shapes: [
      { tag: "circle", attrs: { cx: "11", cy: "11", r: "8" } },
      { tag: "path", attrs: { d: "m21 21-4.3-4.3" } },
    ],
  },
  archive: {
    defaultSize: 14,
    shapes: [
      { tag: "rect", attrs: { x: "2", y: "4", width: "20", height: "5", rx: "1" } },
      { tag: "path", attrs: { d: "M4 9v9a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2V9" } },
      { tag: "path", attrs: { d: "M10 13h4" } },
    ],
  },
  reset: {
    defaultSize: 13,
    shapes: [
      { tag: "path", attrs: { d: "M3 12a9 9 0 1 0 9-9 9.75 9.75 0 0 0-6.74 2.74L3 8" } },
      { tag: "path", attrs: { d: "M3 3v5h5" } },
    ],
  },
  globe: {
    defaultSize: 14,
    shapes: [
      { tag: "circle", attrs: { cx: "12", cy: "12", r: "10" } },
      { tag: "path", attrs: { d: "M12 2a14.5 14.5 0 0 0 0 20 14.5 14.5 0 0 0 0-20" } },
      { tag: "path", attrs: { d: "M2 12h20" } },
    ],
  },
  book: {
    defaultSize: 14,
    shapes: [
      { tag: "path", attrs: { d: "M4 19.5v-15A2.5 2.5 0 0 1 6.5 2H20v20H6.5a2.5 2.5 0 0 1 0-5H20" } },
    ],
  },
  clock: {
    defaultSize: 14,
    shapes: [
      { tag: "circle", attrs: { cx: "12", cy: "12", r: "10" } },
      { tag: "polyline", attrs: { points: "12 6 12 12 16 14" } },
    ],
  },
  bookmark: {
    defaultSize: 14,
    shapes: [{ tag: "path", attrs: { d: "m19 21-7-4-7 4V5a2 2 0 0 1 2-2h10a2 2 0 0 1 2 2v16z" } }],
  },
  trash: {
    defaultSize: 14,
    shapes: [
      { tag: "path", attrs: { d: "M3 6h18" } },
      { tag: "path", attrs: { d: "M19 6v14c0 1-1 2-2 2H7c-1 0-2-1-2-2V6" } },
      { tag: "path", attrs: { d: "M8 6V4c0-1 1-2 2-2h4c1 0 2 1 2 2v2" } },
    ],
  },
  send: {
    defaultSize: 14,
    shapes: [
      { tag: "path", attrs: { d: "m22 2-7 20-4-9-9-4Z" } },
      { tag: "path", attrs: { d: "M22 2 11 13" } },
    ],
  },
  stop: {
    defaultSize: 13,
    shapes: [
      { tag: "rect", attrs: { x: "5", y: "5", width: "14", height: "14", rx: "2", fill: "currentColor", stroke: "none" } },
    ],
  },
  terminal: {
    defaultSize: 14,
    shapes: [
      { tag: "polyline", attrs: { points: "4 17 10 11 4 5" } },
      { tag: "line", attrs: { x1: "12", y1: "19", x2: "20", y2: "19" } },
    ],
  },
  sliders: {
    defaultSize: 13,
    shapes: [
      { tag: "line", attrs: { x1: "4", y1: "21", x2: "4", y2: "14" } },
      { tag: "line", attrs: { x1: "4", y1: "10", x2: "4", y2: "3" } },
      { tag: "line", attrs: { x1: "12", y1: "21", x2: "12", y2: "12" } },
      { tag: "line", attrs: { x1: "12", y1: "8", x2: "12", y2: "3" } },
      { tag: "line", attrs: { x1: "20", y1: "21", x2: "20", y2: "16" } },
      { tag: "line", attrs: { x1: "20", y1: "12", x2: "20", y2: "3" } },
      { tag: "line", attrs: { x1: "2", y1: "14", x2: "6", y2: "14" } },
      { tag: "line", attrs: { x1: "10", y1: "8", x2: "14", y2: "8" } },
      { tag: "line", attrs: { x1: "18", y1: "16", x2: "22", y2: "16" } },
    ],
  },
  eyeOff: {
    defaultSize: 14,
    shapes: [
      { tag: "path", attrs: { d: "M9.88 9.88a3 3 0 1 0 4.24 4.24" } },
      { tag: "path", attrs: { d: "M10.73 5.08A10.43 10.43 0 0 1 12 5c7 0 10 7 10 7a13.16 13.16 0 0 1-1.67 2.68" } },
      { tag: "path", attrs: { d: "M6.61 6.61A13.526 13.526 0 0 0 2 12s3 7 10 7a9.74 9.74 0 0 0 5.39-1.61" } },
      { tag: "line", attrs: { x1: "2", y1: "2", x2: "22", y2: "22" } },
    ],
  },
} as const satisfies Record<string, IconDef>;

export type IconName = keyof typeof ICON_DEFS;

function safeIconSize(size: unknown, fallback: number): number {
  return clampFiniteInt(size ?? fallback, 1, 256, fallback);
}

// Build a real SVG-namespace <svg> node using createElementNS (zero innerHTML).
export function createSvgIcon(name: IconName, size?: number, doc: Document = document): SVGSVGElement {
  const def = ICON_DEFS[name];
  const sz = safeIconSize(size, def.defaultSize);
  const el = doc.createElementNS(SVG_NS, "svg");
  el.setAttribute("width", String(sz));
  el.setAttribute("height", String(sz));
  el.setAttribute("viewBox", "0 0 24 24");
  el.setAttribute("fill", "none");
  el.setAttribute("stroke", "currentColor");
  el.setAttribute("stroke-width", "1.85");
  el.setAttribute("stroke-linecap", "round");
  el.setAttribute("stroke-linejoin", "round");
  el.setAttribute("aria-hidden", "true");
  for (const shape of def.shapes) {
    const child = doc.createElementNS(SVG_NS, shape.tag);
    for (const [k, v] of Object.entries(shape.attrs)) {
      child.setAttribute(k, v);
    }
    el.appendChild(child);
  }
  return el;
}

function renderSvgString(name: IconName, size?: number): string {
  const def = ICON_DEFS[name];
  const sz = safeIconSize(size, def.defaultSize);
  const body = def.shapes
    .map((s) => {
      const attrs = Object.entries(s.attrs)
        .map(([k, v]) => `${k}="${escapeAttr(v)}"`)
        .join(" ");
      return `<${s.tag} ${attrs}/>`;
    })
    .join("");
  return `<svg xmlns="${SVG_NS}" width="${sz}" height="${sz}" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.85" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">${body}</svg>`;
}

export const Icons: Record<IconName, (sz?: number) => string> = Object.fromEntries(
  (Object.keys(ICON_DEFS) as IconName[]).map((name) => [
    name,
    (sz?: number) => renderSvgString(name, sz),
  ])
) as Record<IconName, (sz?: number) => string>;
