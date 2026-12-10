// modules/index.js - the module registry: the switcher's order, titles, icons and keys.
//
// A module is one ES module file, `modules/<id>.js`, loaded on first use, whose default export is:
//
//   export default {
//     async mount(root, ctx) {},   // required. `root` is an empty <section> that the module owns.
//     unmount() {},                // optional. ctx cleanups (keys, events, onCleanup) run after it.
//     onRoute(route) {},           // optional. The hash changed inside the module (#library/loupe?id=3).
//                                  // Without it the module is remounted on such a change.
//     onKey(event, combo) {},      // optional. Keys the registry did not handle; return true if handled.
//   };
//
// `ctx` is described in shell.js (api, store, events, keys, ui, route, navigate, css, signal,
// onCleanup, setTitle). Module state that must survive leaving and re-entering the module lives
// in module-level variables: an ES module is loaded once.
//
// Work packages D2–D6 replace the placeholder file of their module (and add files beside it,
// e.g. modules/library/*.js and modules/library.css); they do not edit the shell or this list.
// Keys a module will implement are reserved in keymap.js so the cheat sheet shows them now.

export const MODULES = [
  {id: "library", title: "Library", glyph: "library", owner: "D2", summary: "Folders, grid, loupe, stars, flags and filters", load: () => import("./library.js")},
  {id: "develop", title: "Develop", glyph: "develop", owner: "D3", summary: "Non-destructive RAW development", load: () => import("./develop.js")},
  {id: "import", title: "Import", glyph: "import", owner: "D4", summary: "Import from any directory: card, drive or folder", load: () => import("./import.js")},
  {id: "storage", title: "Storage", glyph: "storage", owner: "D5", summary: "Plan and apply, tiers, cache and verification", load: () => import("./storage.js")},
  {id: "backup", title: "Backup", glyph: "backup", owner: "D5", summary: "Catalog snapshots and restore", load: () => import("./backup.js")},
  {id: "settings", title: "Settings", glyph: "settings", owner: "D5", summary: "Settings, activity, system and the UI kit", load: () => import("./settings.js")},
];

export const DEFAULT_MODULE = "library";
export const moduleById = (id) => MODULES.find((m) => m.id === id) || null;
