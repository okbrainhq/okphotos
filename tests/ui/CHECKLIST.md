# Web UI checklist (WP-E2)

Every screen, state, key and control that PLAN.md section 9 and the track D rows of section 11
promise, and what covers it. `make test-ui` runs all of the files named here
(`tests/ui/run.sh`); `*.test.mjs` are Node unit tests, `*.smoke.mjs` drive headless Chromium.

Coverage: **M** an existing mock pass (D1–D6), **D** an existing daemon pass, **E2** a pass of
WP-E2 (journey, states, visual, perf or e2.test), **hand** looked at by a person, with the
reason it has no test. "visual" means: screenshot at 1280×800, 1920×1080 and 900×640, and the
structural assertions of `visual.smoke.mjs` (no sideways scrolling, nothing off the window or
clipped without an ellipsis, no overlapping flex siblings, text contrast ≥ 4.5:1 / 3:1, Tab reaches
only visible elements and every one shows a focus ring, no console errors or failed requests).

## Shell (D1)

| Item | Coverage |
|---|---|
| Module switcher, six tabs, `Mod+Alt+1…6`, links focusable | M smoke.mjs; D smoke.mjs; E2 perf (50 switches, keys) |
| `G`, `E`, `D`, `Mod+Shift+I`, `Mod+Alt+J` | M smoke.mjs, library.smoke.mjs; E2 journey (`G` from Import, `D` from Library) |
| Cheat sheet (`?`, `Mod+/`): every registered key, focus trap, Esc | M smoke.mjs and each module pass; E2 visual (three sizes) |
| Dialogs: prompt, confirm (Esc = cancel), typed confirmation, `Mod+Enter` | M smoke.mjs, backup.smoke.mjs; E2 journey (restore typed confirmation on the daemon) |
| Toasts of every kind; error stays; job toasts follow a job | M smoke.mjs |
| Toast under a resting pointer times out (was stuck forever) | E2 hand (found in the journey screenshots; fixed in lib/toast.js; checked with a CDP pointer) |
| Keyboard manager: typing guard, reserved keys, conflicts | M shell.test.mjs, smoke.mjs |
| Status area: roots pips, pending chip, jobs, connection (`live`/`polling`/`offline`) | M smoke.mjs; E2 states (offline, polling, live after restart), visual |
| Connection dot colour: green live, amber polling, red offline (was amber for all) | E2 visual (contrast and screenshots), states screenshots; hand |
| Pending chip without roots: "no roots", links to Settings, no count | E2 states |
| Mock badge only on the mock | M smoke.mjs |
| Theme: OKDisk tokens unchanged; secondary text readable | E2 visual (contrast on every screen) |

## Library (D2)

| Item | Coverage |
|---|---|
| Virtualised grid, 100,000 photos, bounded DOM | M library.smoke.mjs; E2 perf (daemon, 100,000 seeded) |
| Loupe, compare, survey, filmstrip, arrows | M library.smoke.mjs; E2 visual (mock and daemon) |
| Loupe/survey without a preview: "No preview", never a broken-image glyph | E2 visual (daemon screens, 503 thumbnails) |
| Loupe from the grid makes the first photo active (metadata followed only after a click) | E2 visual (daemon loupe screenshot); hand |
| Folder tree, collections, saved filters panel, resizers (keyboard, focus ring) | M library.smoke.mjs; E2 visual (focus walk) |
| Metadata and keyword panels | M library.smoke.mjs |
| Marks: `P` `X` `U` `0`–`5` `[` `]` `6`–`9`, clickable stars and flag, Caps Lock advance | M library.smoke.mjs ("every Library key works") |
| Starring shows the pick flag and "promote pending" within one frame | M library.smoke.mjs; E2 journey and perf (daemon) |
| `Mod+Z` undo mark (rating and flag together) | M library.test.mjs, library.smoke.mjs; E2 journey (daemon agrees) |
| Undo toast text ("on 1 1 photo" fixed) | hand (string fix in library.js) |
| Filter bar (`\`), three rows, facet counts ignoring their own field, lock, `Mod+L`, `Mod+F` | M library.smoke.mjs; E2 journey (daemon), visual (narrow: rows wrap) |
| Filter change repaints under 100 ms | M library.smoke.mjs (best of 3, confirmed up to 8 under load); E2 perf (daemon, best of 3, confirmed up to 8) |
| A refresh during a filter change keeps it a filter change (scroll to top, counted) | E2 perf (found as a flake; fixed in library.js reload) |
| Saved filters: save, apply, rename, delete | M library.smoke.mjs; E2 journey (save on the daemon) |
| Shown / total count always visible | M library.smoke.mjs; E2 journey |
| Empty folder / no match / no library (with Settings and Restore actions) | E2 visual (empty filter), states (no library) |
| URL round trip, reload | M library.smoke.mjs |
| SSE changes repaint without losing scroll or selection | M library.smoke.mjs; E2 states (stream cut and restored, daemon restarted) |
| Export button and `Mod+Shift+E` | M export.smoke.mjs; E2 visual |

## Develop (D3)

| Item | Coverage |
|---|---|
| Canvas, fit / fill / 1:1, `Z`, zoom and pan | M develop.smoke.mjs, develop.test.mjs |
| Every slider of PARAMS.md, double-click reset, typed values, arrow nudges | M develop.smoke.mjs |
| Slider drag within 33 ms on the UI side | M develop.smoke.mjs; E2 perf (daemon, core render reported apart) |
| Histogram with clipping, `J` | M develop.smoke.mjs |
| Before/after `\` | M develop.smoke.mjs |
| WB picker `W` | M develop.smoke.mjs; E2 journey (daemon, synthetic DNG grey ramp) |
| Crop tool `R`, Enter / Esc, rotate, flip | M develop.smoke.mjs; E2 journey (daemon) |
| Copy / paste / sync `Mod+Shift+C/V/S` | M develop.smoke.mjs; E2 journey (copy and paste on the daemon) |
| Presets: apply, save `Mod+Shift+N`, delete | M develop.smoke.mjs; E2 journey (save and apply on the daemon) |
| History, `Mod+Z`, `Mod+Shift+Z` | M develop.smoke.mjs; E2 journey (daemon) |
| Edit saved, survives switch and reload | M develop.smoke.mjs; E2 journey (stored edit read back) |
| Session lost (daemon restart): reopened, renders again, edit saved | E2 states |
| Filmstrip without thumbnails: the kind, not a broken-image glyph | E2 visual/journey screenshots; hand (filmstrip.js fix) |
| Narrow window: toolbar wraps instead of clipping its buttons | E2 visual (narrow) |
| Not developable (JPEG, damaged) | M develop.smoke.mjs |
| "Preview only · original offline" badge (WP-E3): shown when opened from a proxy with `capabilities.full_res` false, editing still renders; hidden when a `develop` event brings `full_res: true`; follows `full_res` events both ways | M proxy.smoke.mjs |

## Import (D4)

| Item | Coverage |
|---|---|
| Typed path, shortcuts, browser, destination, scan, deselect, import, `G` to the grid, keyboard only | M import.smoke.mjs; E2 journey (daemon, real files) |
| Counts and badges: new, duplicate, damaged, collision, ignored | M import.smoke.mjs; E2 journey (daemon: empty and truncated DNG) |
| Damaged-file report (`Shift+D`) | M import.smoke.mjs; E2 journey (daemon) |
| Progress, back-pressure pause and reason, cancel, failed import | M import.smoke.mjs |
| Phase `store` shown ("all files copied; storing…") | E2 e2.test (mock); daemon: internal/ingest `TestImportEventPhases` (copy → store → done) |
| Reload during an import, resumed import recognised by `refs.import_id` | M import.smoke.mjs; E2 import.test (pickAttach with refs) |
| An import started in another tab stays "An import is running" (its second event used to make it ours) | E2 import.smoke.mjs (a second event is sent; found as a load-only flake; fixed in import.js) |
| Saved session dropped when another backend or library made it | E2 e2.test; the daemon passes no longer request the mock's scans (`cdp.mjs` gives every page its own storage) |
| Add in place | M import.smoke.mjs |
| No library: notice with Settings and Restore; Scan does not send a request | E2 states |
| 10,000-file scan scrolls with a bounded DOM | M import.smoke.mjs |

## Storage (D5)

| Item | Coverage |
|---|---|
| Plan grouped by kind, counts and bytes, expand to photos | M storage.smoke.mjs; E2 visual (daemon) |
| Empty groups laid out like the others (the theme's `.empty` rule hit `.st-group.empty`) | E2 visual (daemon and mock screenshots); hand |
| Apply (`A`), progress copy → release, result, failed / retrying / blocked with reasons, Retry | M storage.smoke.mjs; E2 journey (daemon: promotion applied, file on the picked root) |
| Live counts from `batch` events (retrying, blocked); problems refetched only when they change | M storage.smoke.mjs; hand (apply.js) |
| Demotions held, approved separately with a non-default confirm | M storage.smoke.mjs |
| Offline root shown, actions disabled, nothing sent | M storage.smoke.mjs; E2 states (daemon: marker hidden and restored) |
| Library without roots: "storage folders are not set" with a Settings link, no plan promised | E2 states |
| Verify quick and deep, repair plan, each group applies once (`409 plan_empty`) | M storage.smoke.mjs; E2 e2.test (mock agrees with the contract now) |
| Operation log, usage (tiers, cache kinds, inbox), trash | M storage.smoke.mjs; E2 visual |

## Backup (D5)

| Item | Coverage |
|---|---|
| Snapshot list, Back up now (`B`), retention pruned list | M backup.smoke.mjs; E2 journey (daemon: snapshot on the backup root) |
| Schedule (local time; `next_at` local now in the mock), retention (daemon's buckets in the mock) | M backup.smoke.mjs; E2 e2.test |
| Backup root offline: disabled with the reason; a failed backup shows `root_offline` | M backup.smoke.mjs; E2 states (daemon) |
| Restore: root → snapshot → review → typed confirmation → result, reconcile notice | M backup.smoke.mjs; E2 journey (daemon: a later change is gone) |
| New install restore | M backup.smoke.mjs |

## Settings and Activity (D5)

| Item | Coverage |
|---|---|
| Root paths, client checks, server's `root_invalid` per field, markers confirmation, probe results | M settings.smoke.mjs; D settings.smoke.mjs |
| Path pre-check: `in_root` instead of a dot entry that fs/list never lists | hand (roots.js; the mock and the daemon both omit dot names) |
| Offline root: Probe disabled with the reason | M settings.smoke.mjs; E2 states (daemon) |
| Settings form (apply policy, `auto_demote`, verify, cache caps), dotted-field errors | M settings.smoke.mjs |
| STATE / CACHE locations, System tab | M settings.smoke.mjs; D smoke.mjs |
| Activity: jobs, progress, cancel, log, failed job listed | M settings.smoke.mjs; E2 states (failed backup on the daemon) |

## Export (D6)

| Item | Coverage |
|---|---|
| Dialog from Library and Develop, scope, validation, folder chooser, re-attach, two at once, cancel | M export.smoke.mjs |
| JPEG end to end with the size asked for; TIFF follows the capability report | D export.smoke.mjs; E2 journey (from Develop, `caps` checked first) |

## Cross-cutting states

| State | Coverage |
|---|---|
| No library (first run) on every module | E2 states, visual (mock and daemon) |
| No roots configured (restored or seeded catalog) | E2 states |
| Root offline and back | E2 states |
| Job failed | E2 states (backup), M import/storage passes |
| Event stream dropped and reconnected (no replay: refetch) | E2 states (a TCP proxy cuts the stream while the daemon runs) |
| Daemon restarted under the open page (Library, Develop) | E2 states |
| Loading states (module loading, renders, scans) | hand (screenshots; transient by nature, asserted only through "ready" conditions) |
| No console errors or unexpected failed requests during any journey | E2 every pass (`h.clean`); the expected failures are named in the pass |

## Not verifiable here

macOS (the ⌘ glyphs are unit-tested only), Safari and Firefox (Chromium only), real network
mounts (scratch directories stand in for the roots), HiDPI (device scale factor 1), touch input.
