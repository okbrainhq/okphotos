# Vendored OkCore 0.4.2 SDKs (`third_party/okcore/`)

OKPhotos supports standalone clone builds of the C daemon (`make native`, `make build BACKEND=c`,
macOS default `make build` / `make macos-app`) and the OkCore pilot (`make okcore-pilot`) by
shipping full, uncompressed prebuilt OkCore 0.4.2 SDK trees directly in Git (not Git LFS, not
submodules) under:

```
third_party/okcore/<os>-<arch>/
```

## Platforms and pins

All four vendored SDKs are built from OkCore **0.4.2** (commit `77381a9`), and their per-platform
`SHA256SUMS` manifest digests are pinned in `third_party/okcore/sdk.mk`:

| Platform (`<os>-<arch>`) | Host (`uname -s` / `uname -m`) | Make variable in `sdk.mk` | Pinned `SHA256SUMS` SHA-256 |
|---|---|---|---|
| `darwin-arm64` | `Darwin` / `arm64` | `OKCORE_SDK_SHA256_darwin-arm64` | `a3bbda5dab180cd0d5b63c1ae3cfb1274a16e545ca51b82f6c094c0c96c0f122` |
| `darwin-x86_64` | `Darwin` / `x86_64` | `OKCORE_SDK_SHA256_darwin-x86_64` | `e11fefcfeda193236134dd9816540d25b3f4b040c087eb2f7ec1bf16a925457c` |
| `linux-x86_64` | `Linux` / `x86_64` | `OKCORE_SDK_SHA256_linux-x86_64` | `d4eb1a1eae966410534d2e829985ea2d2b1f5af981b342ff13b9c187bdfa0e41` |
| `linux-aarch64` | `Linux` / `aarch64` (`arm64`) | `OKCORE_SDK_SHA256_linux-aarch64` | `a245bb429419ff65d7e2953b90737222b032957ff51b9298809f12a558d0bffb` |

- **Linux ABI note:** `linux-x86_64` and `linux-aarch64` were locally cross-built from OkCore
  `77381a9` using **Zig cc 0.14.1** targeting **`gnu.2.28` glibc** (not musl). On musl Linux or
  older glibc hosts, supply a locally built SDK via `OKCORE_SDK=/path/to/sdk NATIVE_SDK_SHA256=<64-hex>`
  or use Go-only builds (`make build BACKEND=go`).
- **Unknown or unshipped platforms:** fail with a helpful error when building C/native/pilot
  targets; Go-only builds (`make build BACKEND=go`, `make test`, `make core`, `make daemon`) remain
  completely independent and never touch this directory.

## Resolution and overrides

- **Default (always in-tree):** `third_party/okcore/<os>-<arch>/` for the detected host platform.
  The build never silently falls back to a sibling `../okcore/build/sdk` or a stale
  `build/okcore-*` directory.
- **Explicit SDK override:** pass `OKCORE_SDK=/path/to/sdk` (selects the SDK for native, macOS
  app, and pilot) or `NATIVE_SDK=/path/to/sdk` (native and macOS app). Passing both with different
  paths is an error.
- **Trusted local SDK pin override:** pass `NATIVE_SDK_SHA256=<64-hex>` (or
  `OKCORE_SDK_SHA256=<64-hex>`) to pin a reviewed local SDK whose `SHA256SUMS` digest differs from
  `third_party/okcore/sdk.mk`. Empty or malformed digests are always refused.

## Verification order (`verify-sdk.sh`)

Before compiling, linking, or executing **anything** inside the SDK (`bin/ok-embed`, `bin/ok-sdk`,
`lib/libokcore.a`), `third_party/okcore/verify-sdk.sh` enforces:

1. SDK directory and regular (non-symlink) `SHA256SUMS` exist.
2. The SHA-256 of `SHA256SUMS` matches the pinned digest in `third_party/okcore/sdk.mk` (or the
   explicit `NATIVE_SDK_SHA256` / `OKCORE_SDK_SHA256` override).
3. Every line of `SHA256SUMS` is well-formed and includes all required SDK files; no symlinks,
   non-regular files, unlisted/spurious files, or empty directories exist anywhere in the SDK; and
   every file's SHA-256 matches `SHA256SUMS` byte-for-byte.
4. `bin/ok-embed` and `bin/ok-sdk` are executable (`0755`), `VERSION` satisfies the minimum version
   (`0.4.0+` for native, `0.2.0+` for pilot), and `HOST` matches the host OS/architecture.

No script or binary inside the SDK is ever executed during verification.

## Git protections

- **Exact bytes:** root `.gitattributes` marks `third_party/okcore/*/*` and
  `third_party/okcore/*/**` as `-text` so Git never alters line endings or binary bytes.
- **Archives and binaries despite ignores:** root `.gitignore` explicitly un-ignores
  `!third_party/okcore/**` and `!third_party/okcore/**/*.a` so `lib/libokcore.a` and `bin/*` are
  tracked even if a developer's global excludes file ignores `*.a` or `bin/`.
- **No spurious files:** never place `.gitattributes`, `.gitignore`, `.gitkeep`, `.DS_Store`, or
  build output inside `third_party/okcore/<os>-<arch>/`. Every file in a platform directory must
  appear in its `SHA256SUMS` (except `SHA256SUMS` itself).

## Refreshing or adding a vendored SDK

When upgrading OkCore or adding a staged platform SDK from a staging directory (for example
`/path/to/okcore/build/vendor-sdk/<platform>`):

1. **Inspect and verify the staged SDK first** (note its `SHA256SUMS` digest):

   ```sh
   PLAT=darwin-arm64
   STAGED=/path/to/okcore/build/vendor-sdk/$PLAT
   PIN=$( (sha256sum < "$STAGED/SHA256SUMS" 2>/dev/null || shasum -a 256 < "$STAGED/SHA256SUMS") | cut -c1-64 )
   echo "$PLAT pin: $PIN"
   sh third_party/okcore/verify-sdk.sh \
     --sdk "$STAGED" --sha256 "$PIN" --min-version 0.4.0 \
     --platform "$PLAT" --source vendored --check-host 0 \
     --require-file include/ok/jobs.h --require-file web/live.js --require-file web/live.css
   ```

2. **Cleanly replace the in-tree platform directory** (only manifest files + `SHA256SUMS`, no
   spurious files, preserving executable bits on `bin/ok-embed` and `bin/ok-sdk`):

   ```sh
   rm -rf "third_party/okcore/$PLAT"
   mkdir -p "third_party/okcore/$PLAT"
   cp "$STAGED/SHA256SUMS" "third_party/okcore/$PLAT/SHA256SUMS"
   while IFS= read -r line; do
     rel=${line#*  }
     case "$rel" in */*) mkdir -p "third_party/okcore/$PLAT/${rel%/*}" ;; esac
     cp -p "$STAGED/$rel" "third_party/okcore/$PLAT/$rel"
   done < "$STAGED/SHA256SUMS"
   chmod 755 "third_party/okcore/$PLAT/bin/ok-embed" "third_party/okcore/$PLAT/bin/ok-sdk"
   ```

3. **Update the pin** in `third_party/okcore/sdk.mk` (`OKCORE_SDK_SHA256_<platform> := <PIN>`) and
   `OKCORE_VERSION` if the version changed.

4. **Verify tracked bytes, modes, ignores, and standalone clone builds:**

   ```sh
   sh third_party/okcore/verify-sdk.sh \
     --sdk "third_party/okcore/$PLAT" --sha256 "$PIN" --min-version 0.4.0 \
     --platform "$PLAT" --source vendored --check-host 0 \
     --require-file include/ok/jobs.h --require-file web/live.js --require-file web/live.css
   git check-attr text -- "third_party/okcore/$PLAT/SHA256SUMS" "third_party/okcore/$PLAT/lib/libokcore.a"
   git status --ignored -s "third_party/okcore/$PLAT"
   make test-sdk
   ```
