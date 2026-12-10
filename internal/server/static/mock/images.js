// mock/images.js - placeholder renditions for the mock's /img/* endpoints. Purely synthetic:
// gradients and shapes from a seeded PRNG. In a browser with OffscreenCanvas they are JPEG blobs;
// elsewhere (Node tests) they are SVG blobs. Either way they are served as blob: URLs, which the
// CSP allows for images (img-src 'self' blob:). The real server always answers image/jpeg; the SVG
// fallback is a simplification of the mock only.
import {prng} from "./util.js";

const PALETTES = [
  ["#1f3b57", "#c98f4a", "#e8d3a3"], ["#24352a", "#7fa36b", "#d9e2b4"], ["#3a2433", "#c4626a", "#f0c2a0"],
  ["#1d2b3a", "#5f8fb5", "#cfe0ea"], ["#2e2a24", "#a8875a", "#efe1c4"], ["#152a2a", "#4fa39a", "#c6efe4"],
  ["#2b2140", "#8a6bc4", "#e5d6f5"], ["#33261c", "#d17a3a", "#f6d48d"],
];

function shapes(seed) {
  const r = prng(seed * 7919 + 13);
  const pal = PALETTES[seed % PALETTES.length];
  const circles = [];
  for (let k = 0; k < 3 + (seed % 3); k++) {
    circles.push({x: r(), y: 0.2 + r() * 0.6, rad: 0.05 + r() * 0.18, color: pal[1 + (k % 2)], alpha: 0.35 + r() * 0.5});
  }
  return {pal, horizon: 0.45 + r() * 0.25, circles};
}

function svgFor(seed, w, h) {
  const {pal, horizon, circles} = shapes(seed);
  const cs = circles.map((c) =>
    `<circle cx="${(c.x * w).toFixed(1)}" cy="${(c.y * h).toFixed(1)}" r="${(c.rad * Math.min(w, h)).toFixed(1)}" fill="${c.color}" fill-opacity="${c.alpha.toFixed(2)}"/>`).join("");
  return `<svg xmlns="http://www.w3.org/2000/svg" width="${w}" height="${h}" viewBox="0 0 ${w} ${h}">` +
    `<defs><linearGradient id="g" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="${pal[0]}"/><stop offset="1" stop-color="${pal[2]}"/></linearGradient></defs>` +
    `<rect width="${w}" height="${h}" fill="url(#g)"/>${cs}` +
    `<rect y="${(horizon * h).toFixed(1)}" width="${w}" height="${((1 - horizon) * h).toFixed(1)}" fill="${pal[0]}" fill-opacity="0.75"/></svg>`;
}

async function jpegFor(seed, w, h) {
  const {pal, horizon, circles} = shapes(seed);
  const canvas = new OffscreenCanvas(w, h);
  const g = canvas.getContext("2d");
  const grad = g.createLinearGradient(0, 0, 0, h);
  grad.addColorStop(0, pal[0]);
  grad.addColorStop(1, pal[2]);
  g.fillStyle = grad;
  g.fillRect(0, 0, w, h);
  for (const c of circles) {
    g.globalAlpha = c.alpha;
    g.fillStyle = c.color;
    g.beginPath();
    g.arc(c.x * w, c.y * h, c.rad * Math.min(w, h), 0, Math.PI * 2);
    g.fill();
  }
  g.globalAlpha = 0.75;
  g.fillStyle = pal[0];
  g.fillRect(0, horizon * h, w, (1 - horizon) * h);
  g.globalAlpha = 1;
  return canvas.convertToBlob({type: "image/jpeg", quality: 0.82});
}

// Pre-renders the variants. Returns {get(kind, variant, portrait) -> {blob, url, type}}.
export async function makePlaceholders({thumbs = 24, previews = 6} = {}) {
  const canJpeg = typeof OffscreenCanvas === "function";
  const make = async (seed, w, h) => {
    let blob;
    if (canJpeg) {
      try { blob = await jpegFor(seed, w, h); } catch { blob = null; }
    }
    if (!blob) blob = new Blob([svgFor(seed, w, h)], {type: "image/svg+xml"});
    const url = typeof URL.createObjectURL === "function" ? URL.createObjectURL(blob) : null;
    return {blob, url, type: blob.type};
  };
  const sets = {thumb: [[], []], preview: [[], []]};
  const jobs = [];
  for (let k = 0; k < thumbs; k++) {
    jobs.push(make(k, 384, 256).then((v) => { sets.thumb[0][k] = v; }));
    jobs.push(make(k, 256, 384).then((v) => { sets.thumb[1][k] = v; }));
  }
  for (let k = 0; k < previews; k++) {
    jobs.push(make(k, 1536, 1024).then((v) => { sets.preview[0][k] = v; }));
    jobs.push(make(k, 1024, 1536).then((v) => { sets.preview[1][k] = v; }));
  }
  await Promise.all(jobs);
  return {
    get(kind, variant, portrait) {
      const set = sets[kind === "preview" ? "preview" : "thumb"][portrait ? 1 : 0];
      return set[variant % set.length];
    },
    revoke() {
      for (const kind of Object.values(sets)) for (const s of kind) for (const v of s) if (v.url) URL.revokeObjectURL(v.url);
    },
  };
}
