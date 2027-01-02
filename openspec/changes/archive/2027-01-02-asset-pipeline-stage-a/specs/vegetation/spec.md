## ADDED Requirements

### Requirement: Fail-Safe VegetationComponent Hot-Reload Error Reporting & Instance Retention

`VegetationComponent` (`plugins/vegetation/runtime/include/vegetation/components/VegetationComponent.h` / `src/components/VegetationComponent.cpp`) SHALL surface load and bulk-read failures explicitly and preserve existing live vegetation state when a hot-reloaded asset is corrupt or unreadable:
- `VegetationComponent` SHALL expose `const std::string &GetLastLoadError() const noexcept` recording the latest asset-resolution or bulk-instance-read error (cleared when a valid asset is applied or the component is reset/detached).
- When `assetSlot.ConsumeIfReady(...)` reports a failed load (`assetSlot.HasFailed()`), `VegetationComponent` SHALL record the diagnostic in `lastLoadError`, log an error (`LOG_E`), and leave existing `VegetationSystem` palette, placement config, and live instances unchanged.
- When `loaded->Data().instanceCount > 0` and `ReadVegetationInstances(*loaded, loaded->Data(), instances)` returns `false` while `loaded->Data().instances.empty()`, `VegetationComponent` SHALL log an error (`LOG_E`), record a descriptive diagnostic in `lastLoadError`, and return WITHOUT mutating `VegetationSystem` (never silently wiping live vegetation with an empty instance array).
- When `loaded->Data().instanceCount == 0` (legitimately empty vegetation asset) or `ReadVegetationInstances(...)` succeeds (or inline non-bulk `loaded->Data().instances` is populated), `VegetationComponent` SHALL apply palette, placement config, and instances to `VegetationSystem` and clear `lastLoadError`.

#### Scenario: Corrupt hot-reloaded vegetation bulk preserves existing live instances and surfaces diagnostic error

- **WHEN** `VegetationComponent` has loaded valid v1 vegetation instances into `VegetationSystem` and then hot-reloads a v2 `VegetationAsset` whose header declares `instanceCount > 0` with corrupt/missing bulk (or a missing/failed asset product)
- **THEN** `VegetationComponent` logs an error, populates `GetLastLoadError()`, and preserves v1's live `VegetationSystem` instances, palette, and config intact until a valid v3 asset is subsequently published and hot-reloaded
