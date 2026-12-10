# profiles/

Camera profile sources (`*.json`, one per camera) and the generator that compiles them into
`core/src/profile/`. Owned by WP-A3. See `docs/PIPELINE.md` section 2.

Matrix and level values are never typed from memory: `tools/profile-dump` dumps them from a
sample file with LibRaw (a development-time oracle only) and each profile records that provenance.
