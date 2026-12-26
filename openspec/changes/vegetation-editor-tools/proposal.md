> **Current status — 2026-12-24: active.** Prerequisite `2026-12-22-vegetation-aurora-render` is archived and delivered.
> Owner: `vegetation-editor-tools`.

## Why

Vegetation editor tooling is implemented on the aurora sandbox framework (`engine/sandbox` `EditorExtension`, non-Qt), building on the delivered `vegetation` core and Aurora render specs.

## What Changes

- Implement a vegetation editor extension on the aurora sandbox framework.
- Biome authoring (rules, palette, density).
- Density painting/erasing into world-space density maps.
- Editor preview using the same deterministic placement as runtime.
- Bake the configuration into the vegetation asset.

## Capabilities

### New Capabilities

None.

### Modified Capabilities

- `vegetation`: vegetation authoring extension on the aurora sandbox framework.

## Impact

- `engine/sandbox` extension for vegetation (non-Qt); depends on `engine/vegetation` + `plugins/vegetation` and the aurora sandbox render.
- No new third-party dependencies.
