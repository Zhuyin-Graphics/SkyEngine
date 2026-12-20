## MODIFIED Requirements

### Requirement: Generic ReflectedFormView & Selection-Driven Inspector

All configuration, settings, component, and reflected asset-data UIs SHALL bind `PropertyObject`s (`void*` + `const TypeNode*`) to `EditorWidgets::ReflectedFormView` (zero hand-rolled per-config switch forms). `ReflectedForm` SHALL resolve `CommonPropertyKey` metadata (`LABEL`, `TOOLTIP`, `ORDER` applied before field construction, `CATEGORY`, `READONLY`, `RANGE_MIN/MAX/STEP`, `EDITOR_KIND`, `EDITOR_HINT`) and `GetAssetRefInfo()` via `PropertyEditorRegistry`, resolve indexed sequence element types via `ResolveContainerValueTypeInfo` (falling back to `GetTypeNode` without requiring `SerializationContext` registration for template leaf types such as `AssetRef<T>`), allocate nested struct and indexed sequence fields at stable final addresses (capturing non-copyable defaults safely without copying roots), isolate form-local widget registries/popups/drag capture, synchronize `PropertyChangeNotifier` and `CommandService` pre-layout without disrupting active edits, distinguish live `CancelInteractions` (restoring previews before Undo/Redo) from post-release `Abandon` via weak binding generations, and support optional domain-owned edit-command factories. `ReflectedInspectorPanel` (`IEditorPropertySource`) SHALL inspect the selected Actor's components as independent sections (Transform first) separated from the Outliner's Actor-only hierarchy, and `WorldConfigPanel` SHALL bind subsystem configs through the same generic form.

#### Scenario: Nested reflected struct/sequence editing, live preview undo, and safe rebinding

- **WHEN** a user edits a nested inline struct or sequence element (including `std::vector<AssetRef<T>>`) in `ReflectedInspectorPanel`, opens a live color preview, and triggers Undo or switches documents
- **THEN** `CommandService` pre-traversal preparation cancels the live preview before Undo restores the prior value, nested parent chains propagate edits through stable field addresses as one undoable step, `AssetRef<T>` rows select `PropertyEditorKind::Asset` with `control.assetType == GetAssetRefInfo(type)->assetType`, and document replacement abandons obsolete bindings before releasing component storage

#### Scenario: Non-copyable reflected root resets to defaults safely

- **WHEN** `ReflectedFormView` binds a non-copyable polymorphic component and the user resets a modified field to default
- **THEN** defaults are captured via registered constructor/deleter without copying the root, and reset/undo preserves the live object's identity

## ADDED Requirements

### Requirement: First-class AssetRef inspector editing, preferences persistence, and separation from non-asset pickers

`AssetReflectedWidget` SHALL read and write `AssetRef<T>` values through `GetAssetRefInfo()` (`readUuid` / `writeUuid`) and construct typed `Any` payloads matching `descriptor.GetType()` so edits commit cleanly through `CommandService` with full undo/redo support. `PreferencesPersistence` SHALL encode, validate, and decode `AssetRef<T>` fields and `std::vector<AssetRef<T>>` elements directly through `GetAssetRefInfo()` and `ResolveContainerValueTypeInfo` without overwriting live settings on malformed UUID input. Editor-only non-asset ID pickers (such as animation graph internal `"GraphParameter"`, `"GraphState"`, `"GraphNode"`, and `"GraphTransition"` IDs in `GraphProperties`) SHALL use explicit editor UI hints (`EDITOR_KIND` / `EDITOR_HINT`) rather than asset dependency metadata so they never masquerade as cooked asset references.

#### Scenario: Inspector edits AssetRef with undo/redo
- **WHEN** the user picks or clears an asset on an `AssetRef<T>` field (or element of `std::vector<AssetRef<T>>`) in the inspector and then invokes Undo
- **THEN** the underlying `AssetRef<T>` UUID SHALL update through `CommandService` and Undo SHALL restore the previous UUID

#### Scenario: Preferences persistence round-trips AssetRef and rejects malformed UUIDs
- **WHEN** a reflected preference page containing `TaggedAssetRef<"AuroraMaterial">` is persisted and reloaded with valid or corrupted UUID text
- **THEN** valid settings round-trip cleanly while corrupted UUID input returns `PreferenceCode::InvalidData` without overwriting the live field

#### Scenario: Non-asset graph ID pickers stay distinct from cooked asset references
- **WHEN** `GraphProperties` reflects internal graph IDs (`GraphParameter`, `GraphState`, `GraphNode`, `GraphTransition`) alongside real `AssetRef` fields (`skeleton`, `clip`)
- **THEN** the editor graph inspector SHALL still render the appropriate ID picker UI via editor hints, while `CollectReflectedAssetReferences` SHALL report only the real `AssetRef` fields
