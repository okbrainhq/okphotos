// Package sharedpreview implements OKPhotos' shared rendition engine over a shared
// preview fsx.Volume, backed by the local SSD cache and a fallback original renderer.
//
// Each open library creates one Engine bound to the library's lifetime context.
// Shared renditions live at stable paths on the shared volume:
//
//   - thumbnails/{sha[:2]}/{sha}.jpg
//   - previews/{sha[:2]}/{sha}.jpg
//
// Each shared JPEG embeds a compact APP15 freshness marker recording the asset SHA-256,
// rendition kind, edit revision, format version, and a payload integrity hash. The
// marker is verified on read and stripped before writing to the local SSD cache, leaving
// local cache keys, bytes, and HTTP URLs unchanged.
package sharedpreview
