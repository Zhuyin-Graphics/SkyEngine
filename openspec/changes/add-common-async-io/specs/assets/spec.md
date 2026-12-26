## ADDED Requirements

### Requirement: Runtime loading has nonblocking admission over Core IoScheduler

Framework SHALL layer bounded nonblocking admission atop `BulkIoService`, `LoadAssetClosureAsync`, and the Core `IoScheduler`, routing product byte IO through `IoScheduler` and typed CPU decoding through `AssetExecutor::loaderPool`. Cache and in-flight locks SHALL NOT cover file open, reads, checksums, decoding or waits. Synchronous tool/compatibility entry points SHALL remain explicit and SHALL NOT be used by runtime producer or streaming tick paths.

#### Scenario: Concurrent loads of different products
- **WHEN** two products are requested while one read is deliberately blocked
- **THEN** the other request can be admitted and make progress without waiting for a global load lock held across the blocked read

#### Scenario: Duplicate request before metadata completes
- **WHEN** multiple callers request the same current product before its metadata completes
- **THEN** a registered in-flight operation serves them without duplicate physical loading or orphaned Loading assets

### Requirement: Shared readiness graph has stable selected identities

Framework SHALL distinguish CurrentLoadKey, selected LoadOperationId/instance and each consumer's publication serial atop `LoadAssetClosureAsync`. Normal duplicate lookups and dependency references SHALL join the selected operation; explicit reload SHALL advance the registry's selection epoch. Required edges SHALL target MetadataReady or CpuReady in one shared serialized graph, with insertion and cycle detection in the same transaction. Reference-only edges SHALL NOT create CPU waits. Node/edge/depth/control/handle expansion limits SHALL have explicit failure propagation to required parents.

#### Scenario: Concurrent roots discover a cycle
- **WHEN** roots for A and B concurrently discover required CpuReady edges A-to-B and B-to-A
- **THEN** the shared graph rejects the cycle and required parents receive terminal failure instead of creating fresh operation identities that evade cycle detection

#### Scenario: Reload while normal consumers join
- **WHEN** duplicate normal requests join a current load and a later explicit reload advances selection epoch
- **THEN** normal duplicates share the old selected operation, new selection uses a distinct operation, and old results cannot overwrite the new cache entry

### Requirement: Dependency activation does not block a worker

Accepted asset dependency state machines SHALL activate ready CPU work through bounded `AssetExecutor::loaderPool` scheduling with explicit Busy handling. Dependencies SHALL NOT be awaited from their producing worker pool, and completion-triggered child activation SHALL NOT use a full-queue spinning Schedule path. Busy work SHALL remain owned for later activation or explicitly terminate on cancellation/shutdown.

#### Scenario: CPU queue full at dependency completion
- **WHEN** a dependency completes while the shared CPU queue is full
- **THEN** its dependent work remains pending under the scheduler's budget without blocking the completing worker, losing work or publishing the parent prematurely

### Requirement: Application drain covers the complete preparation chain

The existing application/tool shutdown owner SHALL close external `IoScheduler` roots, drain accepted IO scopes, `loaderPool` preparations and destination continuations, and preserve required handler/backend instances, buffers and service/data owners until actual work and owned cleanup have ended. Defining DLL code SHALL remain process-resident under the loader, independently of retained byte budgets and CPU/GPU resource lifetimes. It SHALL keep required destination pumps progressing rather than waiting on work that needs the blocked destination thread.

#### Scenario: Shutdown during decode and late IO completion
- **WHEN** shutdown races a blocked file read, queued decode and accepted main-thread completion
- **THEN** every accepted operation reaches one terminal state, all accepted notifications drain, and required handler/backend objects, result data and byte accounting remain owned through their actual cleanup while defining DLL code remains process-resident

### Requirement: Sub-Bulk independently verifiable physical blocks atop SPRD v3

Framework SHALL extend `SPRD v3` flat UUID products with an opt-in sub-Bulk physical block table (`MAX_HEADER_BYTES = 16 MiB` preserved) so typed logical resources can span multiple independently compressed and CRC32C-checked physical blocks (`~256 KiB` target, `<= 1 MiB` decoded) rather than requiring one mip, LOD or tile layer to fit one physical block. Runtime metadata loading SHALL NOT scan all payload bytes or eagerly read bulk. Counts, ranges, overlap, decoded sizes and format versions SHALL be validated before payload allocation. Legacy unsupported formats (`SPRD v1`/`v2`) SHALL remain explicitly rejected.

#### Scenario: Metadata and one selected sub-Bulk block
- **WHEN** a product contains many sub-Bulk physical blocks and one block is requested
- **THEN** runtime reads and validates bounded header metadata and that block without reading unrelated bulk blocks

#### Scenario: Full offline audit checks every sub-Bulk block
- **WHEN** `AssetTool audit --package` validates a sub-Bulk product
- **THEN** every physical block is checked and an unread corrupted block causes audit failure even if the header alone is valid

### Requirement: Bounded preparation escrow makes progress

Preparation SHALL account for compressed input, decoded output, conversion/native output, scratch and retained buffers. After bounded metadata discovery and required-readiness graph validation, the scheduler SHALL reserve the required closure's conservative peak before any member starts bulk preparation. Units SHALL borrow credit from that escrow in dependency order. A multi-block publication unit SHALL have capacity to complete the entire unit; required handles and control expansion SHALL also be covered. A lowest required working set above hard capacity SHALL explicitly fail (`CapacityExceeded`). Temporarily unavailable external credit SHALL remain observable and cancellable without occupying a worker. Accepted roots SHALL NOT pin partially prepared dependencies while mutually waiting for unreserved output memory.

#### Scenario: Two roots pin separate dependencies under hard cap
- **WHEN** hard cap H is 64 MiB and two roots each require a 20 MiB dependency followed by 30 MiB of preparation
- **THEN** closure escrow admits payload work for a complete feasible closure before partial dependencies of both roots can consume 40 MiB and block both parents

### Requirement: Shared versioned chunk preparation and transactional owner publication

Framework SHALL coalesce compatible preparations by selected immutable `BulkIoService` snapshot identities, block/blob selection, representation recipe/version and complete output-affecting parameters. Compound results SHALL include the full input dependency-snapshot closure in their sharing key. Shared `PreparedBacking` SHALL contain device-independent immutable data; each consumer SHALL hold a distinct `PublicationTicket` carrying its owner session, `deviceEpoch` where applicable, dependency identities and request serial. Workers SHALL consume immutable inputs and produce owned data without modifying live world, scene-cache, renderer-device or Detour state; the domain owner SHALL perform transactional publication (validating tickets, rechecking Recast query-pending gates after lock acquisition, preserving previous resident coordinates on failure, retiring replaced native state off-tick, and routing `ShaderCacheService` byte reads through Core `IoScheduler`).

#### Scenario: Material override, renderer restart, or native layer failure preserves valid state
- **WHEN** image/mesh/shader preparation completes after its material override, scene session or renderer `deviceEpoch` changes, or Recast native installation fails on a later layer of a coordinate
- **THEN** stale tickets are rejected without mutating active caches or resource bindings, and Recast preserves the previous complete resident coordinate with no partial installation

### Requirement: Streaming diagnostics expose actual work

Consumers SHALL expose queued, physically active, ready, resident, failed and retained-byte measurements as applicable, with IO, preparation and publication timing separated. Cancellation SHALL NOT release actual in-flight accounting before work terminates. Mixed-load validation SHALL record producer submission latency and frame time independently of background throughput.

#### Scenario: Cancelled work still running
- **WHEN** a cancelled native read or navigation query remains executing
- **THEN** active work and retained memory still include it and new admission cannot bypass its configured capacity
