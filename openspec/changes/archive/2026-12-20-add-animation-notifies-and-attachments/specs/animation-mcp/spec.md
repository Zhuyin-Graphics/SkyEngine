## ADDED Requirements

### Requirement: Notify State Authoring, Montage Preview & Attachment Binding MCP Parity

`Animation.Editor.Mcp.Static` SHALL extend `sky://animation/schema` with `AnimNotifyTargetKind`, `AnimEventPhase`, and updated `SocketAttachmentComponentData` fields; `animation_clip` SHALL accept spatial target bindings, `minWeight`, and `notifyStates` / `upsertNotifyStates`; `animation_scene_edit` SHALL accept `attachment.slotName`, `followPosition`, `followRotation`, `blendDuration`, `scaleRule`, `missingPolicy`, and `signalBindings`; and `animation_preview` SHALL support `play_montage` / `stop_montage` actions and report `recentEvents` from the live animation instance while `CharacterPreview` supports optional preview socket mesh attachment and live recent signal inspection.

#### Scenario: MCP authors notify states, triggers montage preview, and inspects fired events

- **WHEN** an MCP client creates or edits a `.anim` clip with spatial `events` and `notifyStates` via `animation_clip`, configures `attachment.signalBindings` via `animation_scene_edit`, and invokes `animation_preview` with `play_montage` or `evaluate`
- **THEN** `.anim` v5 source validates and saves cleanly, `animation_scene_edit` commits all attachment fields atomically through `CommandService`, and `animation_preview` triggers the montage slot and returns fired `recentEvents`
