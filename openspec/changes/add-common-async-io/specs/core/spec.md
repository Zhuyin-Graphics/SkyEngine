## ADDED Requirements

### Requirement: Checked stable range sources

Core SHALL provide a stable read-handle abstraction and checked 64-bit positional reads independent of asset, renderer and plugin-domain types (layered over existing `IFile::GetSize` / `ReadRange`). Backend capabilities SHALL distinguish immutable-version content from mutable sources, along with alignment, transfer, execution, concurrency and cancellation capabilities. Open, range validation, short read, unsupported capability and native IO failure SHALL have explicit results. Range arithmetic and allocation limits SHALL be checked before allocating. An accepted open operation SHALL perform file open/stat outside the submitting producer thread. Stable object identity SHALL NOT be advertised as preservation of content against in-place writes.

#### Scenario: Large offset and invalid range
- **WHEN** a source supports a valid range above 2 GiB, or a caller submits an overflowing or out-of-bounds range
- **THEN** the valid request reads the specified bytes without narrowing the offset, while the invalid request fails explicitly without allocating its declared payload

#### Scenario: Replaced path
- **WHEN** a path is atomically replaced after a read handle is opened
- **THEN** reads on that handle continue to address the selected old object, or the source explicitly reports that this capability is unsupported before accepting snapshot reads

#### Scenario: Mutable file changes in place
- **WHEN** a mutable source is overwritten or truncated after a handle is opened
- **THEN** the service does not claim immutable old-content semantics, and expected-content validation failure invalidates the preparation instead of publishing new content under an old snapshot identity

### Requirement: Bounded nonblocking admission

The shared Core `IoScheduler` service SHALL bound queued requests, active native reads, live consumer interests, retained result bookkeeping, open handles and bytes. Submission SHALL return Accepted, Busy, Closed or an explicit invalid/unsupported/capacity status without file IO, waiting for capacity or spinning on a full execution queue. Rejected submissions SHALL preserve caller-owned inputs. Accepted work SHALL remain owned until one terminal completion, including cancellation/drain, and SHALL NOT be silently dropped while awaiting external capacity.

#### Scenario: Saturated service
- **WHEN** native reads are blocked and the configured request or byte capacity is exhausted
- **THEN** another submission returns Busy without waiting, no work is silently dropped, and admitted requests retain their resources

### Requirement: Priority and progress

The Core `IoScheduler` service SHALL support priority, consumer WDRR fairness and aging for admitted work. Shared queued operations SHALL inherit the highest live priority and earliest live deadline, recomputing them on attach, update and cancellation. Per-backend active operations SHALL be controlled separately from blocking-worker count. Deficit scheduling configuration SHALL permit at least one maximum supported segment to be dispatched. Deadlines SHALL be soft scheduling targets and SHALL NOT imply hard real-time completion or early release of in-use resources. CPU decoding and domain callbacks SHALL execute outside IO workers.

#### Scenario: Continuous high priority arrivals
- **WHEN** background reads are admitted before a continuous stream of higher-priority work
- **THEN** the configured fairness and aging policy allows admitted background work to advance while maintaining all capacity limits

#### Scenario: Critical consumer joins a background read
- **WHEN** a Critical consumer attaches to an already queued Background physical read
- **THEN** the shared operation is reprioritized for all eligible live sponsors without duplicate unbounded queue records, and cancellation of that consumer recomputes the remaining priority

### Requirement: Control operations retain progress capacity

Cancellation, close, native completion and CPU completion SHALL NOT require space in a saturated ordinary admission queue. Dispatch SHALL reserve its completion-record capacity before work starts. Control updates SHALL be coalesced within bounded accepted-ticket state. A root SHALL reserve finite control and required-handle expansion credits; internal expansion exceeding that plan SHALL explicitly fail rather than indefinitely hold parents while waiting for child capacity.

#### Scenario: Parents consume all ordinary capacity
- **WHEN** accepted parent scopes discover dependencies while ordinary request capacity is full
- **THEN** their reserved expansion credits allow bounded continuation or explicit CapacityExceeded failure, and cancellation/completion can still drain the system

### Requirement: Completion follows actual native work

Requests SHALL reuse the Core Completion protocol. Cancellation SHALL be a request, not proof that native work or reader ownership has ended. The service SHALL retain the handle, buffer and required backend instance/state until actual work exits and terminal publication occurs. The loader SHALL keep defining DLL code process-resident independently of these data owners; code residency SHALL NOT establish initialized service readiness. Short reads and cancellation SHALL NOT expose partially filled buffers as successful results.

#### Scenario: Cancellation during a noninterruptible read
- **WHEN** a running read is cancelled but the backend cannot interrupt it
- **THEN** its active slot and writable buffer remain owned until the read exits, after which one terminal result is published

### Requirement: Owned buffers retain byte accounting

Successful data SHALL be returned through immutable owned buffers or views. The byte-accounting lease and backend ownership state SHALL remain valid until the last retained view releases them, including after service Close. Physical backing shared by multiple views SHALL be charged once; decoded output and scratch SHALL be separately accounted for by their preparing owner.

#### Scenario: Retained view after completion and close
- **WHEN** a consumer retains a result view after native completion and service close
- **THEN** its bytes remain readable and charged, and neither its budget state nor owned backend state references a destroyed service object

### Requirement: Shared reads preserve consumer interests

Exact duplicate handle/range reads SHALL support sharing one physical read. Each consumer SHALL retain independent interest and cancellation state; cancelling one consumer SHALL NOT cancel another consumer's needed work or modify an already published shared result. Physical resources SHALL remain owned until actual shared work has ended.

The final-interest cancellation, closing the join gate and removal from the coalescing table SHALL be one serialized transition. An operation closed to joins SHALL NOT be resurrected; a later request SHALL use a new operation identity. No new segment SHALL issue after final-interest cancellation, while already issued segments SHALL drain.

#### Scenario: One of two consumers cancels
- **WHEN** two consumers request the same handle/range and one cancels
- **THEN** one physical read serves the remaining consumer successfully and all consumers eventually observe their own terminal outcome

#### Scenario: Last cancellation races a new join
- **WHEN** the last live consumer cancels concurrently with a new identical request
- **THEN** the join is either registered before closure or receives a new operation, with no lost completion, revived cancelling operation or reuse of a still-written buffer

### Requirement: Explicit continuation destination

External continuations SHALL use the existing destination-executor subscription protocol, including capacity reservation, Busy behavior and single delivery. Accepted callback data and destination-executor instances SHALL remain owned through notification drain, while the loader keeps defining DLL code process-resident. IO completion SHALL NOT execute world, UI or renderer mutations inline on an IO worker. Polling SHALL remain supported without requiring a continuation.

#### Scenario: Completion races subscription
- **WHEN** a read completes concurrently with an accepted subscription
- **THEN** the callback runs once on the selected executor and observes the same immutable published result

### Requirement: Close drains accepted scopes

The process-shared service SHALL have explicit initialization, root-admission close and drain behavior. Closing root admission SHALL reject new roots while allowing bounded internal work of accepted scopes, or explicitly cancelling those scopes and completing their parent state machines. Child registration and scope cancellation SHALL be serialized; registration leases SHALL account for accepted producers that can still add children. Generic CPU/owner work obligations SHALL explicitly complete once after actual work exits. Runtime shutdown SHALL withdraw services and drain started work and accepted continuations before destroying their actual data, backend and destination-executor owners. Defining DLL code SHALL remain resident until process exit; binary replacement or removal SHALL take effect after process restart. Session identity SHALL reject old completions after restart.

WorkDrained SHALL mean all work and registration obligations have ended and terminal completion can publish. Notification delivery and retained memory SHALL remain separately observable; completion publication SHALL NOT depend on delivery of callbacks that publication itself enables.

#### Scenario: Close between metadata and dependent reads
- **WHEN** shutdown begins after metadata read but before an accepted scope schedules dependencies
- **THEN** the scope either completes its bounded internal work or terminates explicitly as cancelled/failed, with no indefinitely pending parent or lost notification

#### Scenario: Cancellation races dependency registration
- **WHEN** cancellation races a parser registering its next required child
- **THEN** cancellation rejects later registration, or the registered child is counted and drained, and the parent cannot publish while a registration lease can still create accepted work

#### Scenario: Restart with retained old results
- **WHEN** a new service session starts while external code still retains old completed buffers
- **THEN** those buffers remain valid but their old-session work cannot enter the new session's queues or consumer state
