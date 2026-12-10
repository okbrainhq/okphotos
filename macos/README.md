# macos/

The macOS menu bar launcher and the bundle script, ported from OKDisk's `macos/` by WP-E4.
The macOS build of `okphotosd` must link system libraries only; the root `Makefile` already
fails the build on any non-system dylib (`otool` gate).
