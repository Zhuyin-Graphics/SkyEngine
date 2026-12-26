## MODIFIED Requirements

### Requirement: Independent Audio Assets, Load Modes & Sole Metadata Ownership

`engine/audio/assets` (`Audio.Assets.Static`, linking only `Audio` and `Framework`) SHALL own versioned `AudioClipData` (`magic = 0x43445541` `"AUDC"`, `version = 1`, storing `AudioClipDesc` — duration, channel count, sample rate, `InMemory` vs on-demand `Streaming` load mode, default bus, loop default — plus `encodedOffset` and `encodedSize` Bulk slice descriptors in the `SPRD v3` header, retiring unversioned inline audio headers), `AudioSourceData`, `AudioListenerData`, and asset resolution across development loose files and packaged bundles, while `Audio.Metadata` SHALL be the sole process-wide reflection and `AudioClip` asset handler owner (validating Bulk slice bounds via `ValidateProductBulk` and reusable across session restarts without duplicate reflection). `SkyAudio.Builder` SHALL write raw encoded audio bytes exclusively to `SPRD v3` Bulk via `AssetBase::AddBulk`, `CreateAudioClipFromAsset` SHALL read encoded audio bytes on demand via `AssetBase::ReadBulk`, and `AudioClip` payloads SHALL remain device-independent so cached clips safely outlive device shutdown.

#### Scenario: AUDC v1 header + Bulk split cooks and plays without inline header bloat

- **WHEN** `SkyAudio.Builder` cooks a WAV/MP3/FLAC/OGG clip, `Audio.Metadata` reloads the `SPRD v3` header, and `CreateAudioClipFromAsset` initializes a backend clip
- **THEN** the `SPRD v3` header contains only compact `AUDC v1` metadata and slice bounds while raw audio bytes reside solely in Bulk, `ValidateProductBulk` rejects out-of-range slices, `CreateAudioClipFromAsset` reads encoded bytes via `ReadBulk`, and unversioned legacy audio products are rejected
