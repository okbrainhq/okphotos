# OKPhotos

Build, test and run entry points are in the root `Makefile` (its header lists every target);
the plan is `PLAN.md`, the gates `docs/GATES.md`.

## Backends: `make build BACKEND=go|c` (Linux)

OKPhotos keeps two daemons, both supported:

| `BACKEND` | Builds | Own output | Needs |
|---|---|---|---|
| `go` (default, also when unset) | C core, Go daemon, tools - exactly as plain `make build` | `build/okphotosd` | Go 1.22+, no SDK |
| `c` | C core + the existing `make native` target; never runs Go | `build/okphotos-native` | OkCore 0.3.0 SDK |

```
make build                                  # = BACKEND=go
make build BACKEND=c OKCORE_SDK=$PWD/build/okcore-0.3.0
make -C /path/to/okcore/build/sdk fetch DEST=$PWD/build/okcore-0.3.0   # SDK, offline copy
```

- On Linux every successful build also points **`build/selected/okphotosd`** at the backend
  it just built (relative symlink, replaced atomically). Each backend's own output stays where
  it was; switching needs no `make clean`.
- A failed build exits non-zero and leaves `build/selected/okphotosd` unchanged; nothing falls
  back to an older binary of the requested backend. If `build/selected` is a symlink or
  `build/selected/okphotosd` is a real file, the build refuses and changes neither.
- Empty or unknown `BACKEND` (only `go` and `c`, case-sensitive) is an error before anything
  builds. `BACKEND=c` is for `make build` only and Linux only; macOS is unchanged.
- No build runs a daemon or touches `var/` or a native root. The C SDK is pinned and checked
  as described in `native/README.md`.

`make test-backend` (alias `make test-backend-switch`; opt-in, not in `make test`/`ci`) runs `tests/backend/switch.sh`:
go -> c -> go -> plain `make` in `build/backend-switch` without cleaning, with a trapped `go`
shim for the C builds, a failed C build, invalid values, `make -j4`, and the two refusals.
