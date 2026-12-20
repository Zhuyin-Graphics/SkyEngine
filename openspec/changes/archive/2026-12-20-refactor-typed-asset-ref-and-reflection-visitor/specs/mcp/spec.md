## MODIFIED Requirements

### Requirement: Transport-Free Engine MCP Interface, Cross-DLL Registry & Reflection Schema Builder

`engine/mcp` SHALL provide a static `Mcp` interface library linking only `Framework` and `Core` (zero plugin, UI, render, or network dependencies), exposing process-wide `Singleton<McpRegistry>` for symmetric cross-DLL `RegisterTool`/`RegisterResource` and provider unregistration (rejecting duplicate tool names and removing each provider's entries on `Shutdown()`). All contiguous MCP enums (`McpErrorCode`, `McpPermissionTier`: `READ_ONLY`, `EDITOR_SAFE`, `ASSET_AND_CONSOLE`, `SCRIPT_EXEC`; `McpContentBlock::Type`: `TEXT`, `IMAGE`, `RESOURCE_LINK`) SHALL define exclusive `END` sentinels validated before casting without overwriting existing caller outputs. `McpSchemaBuilder` SHALL deterministically convert registered `SerializationContext` `TypeNode` graphs (primitives, enums, nested structs, `AssetRef<T>` via `GetAssetRefInfo()` auto-emitting `"type": "string"`, `"format": "uuid"`, and `"x-assetType"`, `Sequence`, `FixedArray`, `Optional`, `Associative`, and `CommonPropertyKey` UI/range metadata, guarding recursive cycles) into JSON Schema Draft 2020-12 without per-type hand-written schema code or legacy `CommonPropertyKey::ASSET_TYPE` tags.

#### Scenario: Cross-DLL provider lifecycle and exclusive END enum validation

- **WHEN** core, editor, Aurora, Animation, and Particle modules register tools/resources into `McpRegistry` during `Init()` and an external IPC payload supplies `McpErrorCode::END` or an out-of-range integer
- **THEN** `McpRegistry` exposes all unique tools uniformly across DLLs, rejects duplicate names, unregisters each owner cleanly on `Shutdown()`, and enum parsing rejects out-of-range/END values without modifying existing output

#### Scenario: Reflection metadata generates deterministic JSON Schema including typed AssetRef x-assetType

- **WHEN** `McpSchemaBuilder` inspects registered structs containing numeric ranges, enums, sequences, nested structs, `AssetRef<AudioClip>`, and `std::vector<AssetRef<AuroraMaterial>>`
- **THEN** it emits deterministic JSON Schema matching exact primitive types, enum labels/values, range bounds, item schemas, and automatic `"format": "uuid"` / `"x-assetType"` annotations derived from `GetAssetRefInfo()` while terminating safely on recursive graphs
