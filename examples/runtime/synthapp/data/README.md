# Synthetic gameplay data (C003 phase 4)

Independently written example documents in MSix gameplay's formats
(`schemas/appearance.v1.schema.json`, `docs/gameplay/PROPERTY.md`). They contain no data from
any real game. `msix_rt_synthapp_mapping_consumer` translates them for SynthApp through
`sdk/gameplay_mapping.hpp`; `runtime.synthapp.mapping` checks the outcome.

| File | Expected outcome in SynthApp |
|---|---|
| `appearance_human_ok.json` | Accepted and applied to a new `synth.human` |
| `appearance_human_unsupported.json` | Rejected: eye colour, hair highlight, facial hair, face shape, tattoos, an extension and a texture variant are not supported by SynthApp |
| `appearance_human_range.json` | Rejected: palette index, morph value and drawable out of range; unknown clothing slot |
| `appearance_human_change.json` | Translated; the provider refuses `body.height` after creation (reported at `/body/height`) |
| `appearance_robot_ok.json` | Accepted: robots have a paint palette and an antenna slot only |
| `property_*.json` | See `property_cases.txt` |
