// lib/icons.js - the OKPhotos icon set: single-path, 24×24, 2 px stroke, square caps, drawn for
// this project in the OKDisk style (a few shapes come from OKDisk's browser.js, the owner's own
// project). No icon font, no external file: every icon is an inline <svg> built from a path.
//
//   icon("star")                    stroked
//   icon("star", {filled: true})    filled with currentColor (stars, flags, dots)
//   icon("x", {label: "Close"})     exposed to assistive tech; otherwise aria-hidden
//
// Elements with data-icon="name" in index.html get their icon from `hydrateIcons()`.

const NS = "http://www.w3.org/2000/svg";

export const PATHS = {
  // brand and modules
  brand: "M3 7h4l2-3h6l2 3h4v13H3zm9 3.5a3.5 3.5 0 1 0 0 7 3.5 3.5 0 1 0 0-7z",
  library: "M3 3h8v8H3zm10 0h8v8h-8zM3 13h8v8H3zm10 0h8v8h-8z",
  develop: "M4 21v-7m0-4V3m8 18v-9m0-4V3m8 18v-5m0-4V3M1 14h6m2-6h6m2 8h6",
  import: "M12 3v12m-5-5 5 5 5-5M3 15v6h18v-6",
  storage: "M4 4h16v5H4zm0 6h16v5H4zm0 6h16v4H4zm3-9.5h.01M7 12.5h.01M7 18h.01",
  backup: "M4 4h16v5H4zm1 5h14v11H5zm5 4h4",
  settings: "M12 8.5a3.5 3.5 0 1 0 0 7 3.5 3.5 0 1 0 0-7zM12 2v3m0 14v3M2 12h3m14 0h3M4.9 4.9 7 7m10 10 2.1 2.1M4.9 19.1 7 17M17 7l2.1-2.1",
  activity: "M3 12h4l3-7 4 14 3-7h4",
  // library views
  grid: "M3 3h5v5H3zm6.5 0h5v5h-5zM16 3h5v5h-5zM3 9.5h5v5H3zm6.5 0h5v5h-5zm6.5 0h5v5h-5zM3 16h5v5H3zm6.5 0h5v5h-5zm6.5 0h5v5h-5z",
  loupe: "M3 4h18v16H3zm3 13 4-5 3 3 2-2 3 4",
  fullscreen: "M4 9V4h5M15 4h5v5M20 15v5h-5M9 20H4v-5",
  "fullscreen-exit": "M9 4v5H4M20 9h-5V4M15 20v-5h5M4 15h5v5",
  compare: "M3 5h8v14H3zm10 0h8v14h-8z",
  survey: "M2 6h6v5H2zm7 0h6v5H9zm7 0h6v5h-6zM2 13h6v5H2zm7 0h6v5H9z",
  filmstrip: "M2 6h20v12H2zm4 0v12M18 6v12M2 9h4m-4 3h4m-4 3h4m12-6h4m-4 3h4m-4 3h4",
  folder: "M3 6h6l2 2h10v11H3z",
  "folder-open": "M3 6h6l2 2h8v3M3 6v13h15l3-8H7l-4 8",
  "folder-plus": "M3 6h6l2 2h10v11H3zm9 4v6m-3-3h6",
  collection: "M5 3h14v18l-7-5-7 5z",
  "saved-filter": "M3 4h18l-7 8v6l-4 2v-8z",
  // marks
  star: "M12 3l2.7 5.6 6.1.8-4.5 4.2 1.1 6.1L12 16.8l-5.4 2.9 1.1-6.1-4.5-4.2 6.1-.8z",
  flag: "M5 21V4m0 0h11l-2 4 2 4H5",
  reject: "M5 21V4m0 0h11l-2 4 2 4H5m4-6 4 4m0-4-4 4",
  label: "M3 12l9-9h9v9l-9 9zm13-5h.01",
  // status
  check: "M4 12l5 5L20 6",
  x: "M6 6l12 12M18 6 6 18",
  info: "M12 2a10 10 0 1 0 0 20 10 10 0 1 0 0-20zm0 9v6m0-10h.01",
  warn: "M12 3 2 21h20zm0 6v6m0 3h.01",
  error: "M12 2a10 10 0 1 0 0 20 10 10 0 1 0 0-20zM8 8l8 8m0-8-8 8",
  success: "M12 2a10 10 0 1 0 0 20 10 10 0 1 0 0-20zM7 12l3.5 3.5L17 9",
  dot: "M12 8a4 4 0 1 0 0 8 4 4 0 1 0 0-8z",
  offline: "M3 3l18 18M8.5 8.6A6 6 0 0 0 6 13H5a4 4 0 0 0 0 8h12m3.8-1.5A4 4 0 0 0 19 13h-.2A7 7 0 0 0 10.4 6.2",
  pending: "M12 2a10 10 0 1 0 0 20 10 10 0 1 0 0-20zm0 5v5l3 3",
  lock: "M5 11h14v10H5zm3 0V7a4 4 0 0 1 8 0v4",
  unlock: "M5 11h14v10H5zm3 0V7a4 4 0 0 1 7.7-1.5",
  // actions and navigation
  plus: "M12 5v14M5 12h14",
  minus: "M5 12h14",
  refresh: "M20 11a8 8 0 1 0-2 6m2-13v7h-7",
  search: "M10.5 3a7.5 7.5 0 1 0 0 15 7.5 7.5 0 1 0 0-15zM16 16l5 5",
  filter: "M3 5h18M6 12h12m-8 7h4",
  trash: "M4 7h16m-14 0 1 13h10l1-13m-9 0V4h6v3m-5 3v6m4-6v6",
  edit: "m14 6 4 4M4 20l4-1 12-12-4-4L4 15z",
  copy: "M8 8h12v12H8zM4 16V4h12",
  paste: "M8 4h8v3H8zM6 5H4v16h16V5h-2m-9 8h6m-6 4h4",
  undo: "M9 14 4 9l5-5M4 9h11a5 5 0 0 1 0 10h-3",
  redo: "m15 14 5-5-5-5m5 5H9a5 5 0 0 0 0 10h3",
  upload: "M12 16V4m-5 5 5-5 5 5M4 15v5h16v-5",
  download: "M12 4v12m-5-5 5 5 5-5M4 15v5h16v-5",
  play: "M7 4v16l13-8z",
  pause: "M7 4h4v16H7zm6 0h4v16h-4z",
  stop: "M6 6h12v12H6z",
  more: "M5 12h.01M12 12h.01M19 12h.01",
  menu: "M4 6h16M4 12h16M4 18h16",
  chevron: "m9 5 7 7-7 7",
  "chevron-down": "m5 9 7 7 7-7",
  "chevron-left": "m15 5-7 7 7 7",
  "chevron-up": "m5 15 7-7 7 7",
  "arrow-left": "M19 12H5m7 7-7-7 7-7",
  "arrow-right": "M5 12h14m-7-7 7 7-7 7",
  "arrow-up": "M12 19V5m-6 6 6-6 6 6",
  "arrow-down": "M12 5v14m-6-6 6 6 6-6",
  external: "M14 4h6v6m0-6-9 9M18 14v6H4V6h6",
  keyboard: "M2 6h20v12H2zm4 4h.01M10 10h.01M14 10h.01M18 10h.01M6 14h.01M8 14h8m2 0h.01",
  help: "M12 2a10 10 0 1 0 0 20 10 10 0 1 0 0-20zM9.2 9a3 3 0 0 1 5.8 1c0 2-3 2.5-3 4.5m0 3h.01",
  eye: "M2 12s3.6-7 10-7 10 7 10 7-3.6 7-10 7S2 12 2 12zm10-3a3 3 0 1 0 0 6 3 3 0 1 0 0-6z",
  "eye-off": "M3 3l18 18M10.6 5.1A10 10 0 0 1 12 5c6.4 0 10 7 10 7a17 17 0 0 1-3 3.8M6.2 6.3A17 17 0 0 0 2 12s3.6 7 10 7a9.6 9.6 0 0 0 5-1.4M9.9 9.9a3 3 0 0 0 4.2 4.2",
  // storage and import
  drive: "M3 13l2.5-8h13L21 13v6H3zm0 0h18M7 16h.01m3.99 0h.01",
  card: "M6 2h9l4 4v16H6zm3 0v4m3-4v4m3-4v4",
  home: "M3 11 12 3l9 8M5 9.5V21h5v-6h4v6h5V9.5",
  computer: "M3 4h18v12H3zm5 17h8m-4-5v5",
  file: "M6 3h8l4 4v14H6zm8 0v5h4",
  image: "M3 4h18v16H3zm5 4.5a1.5 1.5 0 1 0 0 3 1.5 1.5 0 1 0 0-3zM21 16l-5-5-9 9",
  shield: "M12 3 5 6v6c0 5 3.5 8 7 9 3.5-1 7-4 7-9V6z",
  swap: "M3 7h17m-4-4 4 4-4 4M21 17H4m4-4-4 4 4 4",
  // develop tools
  crop: "M6 2v16h16M2 6h16v16",
  eyedropper: "m14 4 6 6M17 3l4 4-3 3-4-4zM14 6 4 16v4h4l10-10",
  histogram: "M3 21h18M5 21v-6m3 6V9m3 12v-4m3 4V5m3 16v-8m3 8v-3",
  "before-after": "M3 4h18v16H3zm9 0v16M6 15l3-4 3 4",
  clip: "M3 3h18v18H3zm0 0 18 18",
  rotate: "M4 12a8 8 0 1 0 2.3-5.7M4 4v5h5",
  flip: "M12 3v18M4 7l5 5-5 5zm16 0-5 5 5 5z",
  sparkle: "M12 3v6m0 6v6M3 12h6m6 0h6",
  brush: "m19.5 3.5 1 1-9.5 9.5-2-2 9.5-9.5zM9 12c-2.5.5-3.5 2-4 5-1 .8-1.5 1.5-2 2 2.5 1 6 .5 7.5-1.5 1-1.3 1-2.8.5-3.5",
  eraser: "m16 4 5 5-9.5 9.5H6L3 15.5 14.5 4zm-6.5 6.5 5 5M11.5 18.5H21",
  layers: "M12 3 2 8l10 5 10-5-10-5zM2 13l10 5 10-5M2 18l10 5 10-5",
};

export function icon(name, {filled = false, label = null, cls = null} = {}) {
  const d = PATHS[name];
  if (!d) throw new Error(`unknown icon: ${name}`);
  const svg = document.createElementNS(NS, "svg");
  svg.setAttribute("viewBox", "0 0 24 24");
  svg.setAttribute("fill", filled ? "currentColor" : "none");
  svg.setAttribute("stroke", "currentColor");
  svg.setAttribute("stroke-width", "2");
  svg.setAttribute("stroke-linecap", "square");
  svg.setAttribute("stroke-linejoin", "miter");
  svg.classList.add("icon", `icon-${name}`);
  if (cls) svg.classList.add(...cls.split(" "));
  if (label) {
    svg.setAttribute("role", "img");
    svg.setAttribute("aria-label", label);
  } else {
    svg.setAttribute("aria-hidden", "true");
  }
  const path = document.createElementNS(NS, "path");
  path.setAttribute("d", d);
  svg.append(path);
  return svg;
}

export function hydrateIcons(root = document) {
  for (const node of root.querySelectorAll("[data-icon]")) {
    if (node.querySelector("svg")) continue;
    node.prepend(icon(node.dataset.icon, {filled: node.hasAttribute("data-icon-filled")}));
  }
}

export const iconNames = () => Object.keys(PATHS);
