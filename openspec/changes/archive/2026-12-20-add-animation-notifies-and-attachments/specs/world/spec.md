## ADDED Requirements

### Requirement: Domain-neutral cross-DLL World signal bus

`engine/framework` SHALL provide a `WorldSignal` payload (carrying `world`, `actor`, `sourceSystem`, `tag`, `phase` in `[Instant, StateBegin, StateTick, StateEnd]`, `endReason` in `[Completed, Interrupted, Reset, Detached]`, `stateInstanceId`, `worldTransform`, `velocity`, `intensity`, `normalizedTime`, `payloadJson`, and `depth`), `IWorldSignalListener` / `WorldSignalEvent = Event<IWorldSignalListener>` keyed by `World *`, and `World::DispatchSignal(WorldSignal)` enforcing a bounded re-entrancy depth (`<= MAX_WORLD_SIGNAL_DEPTH`). `WorldSignal` SHALL contain only `Core` value types and SHALL NOT reference domain types from `Animation`, `Audio`, `Particle`, or renderer modules.

#### Scenario: Chained cross-subsystem signals deliver across DLLs and stop infinite cycles

- **WHEN** a subsystem dispatches a `WorldSignal` on a `World`, a first listener reacts by dispatching a secondary `WorldSignal`, and a cyclic listener attempts unbounded recursion
- **THEN** listeners bound to that `World` receive signals in dispatch order with incremented `depth`, secondary signals within `MAX_WORLD_SIGNAL_DEPTH` succeed, and recursive dispatches exceeding `MAX_WORLD_SIGNAL_DEPTH` are rejected cleanly without crashing

### Requirement: Deterministic World subsystem execution phases

`IWorldSubSystem` SHALL expose `WorldSubSystemPhase` (`Input`, `Simulation`, `Pose`, `Effect`, `Presentation`, with exclusive `END` sentinel), `GetTickPhase()`, `GetTickOrder()`, and `PostTick(float)` with backward-compatible defaults (`Simulation`, `0`, no-op), and `World::Tick` SHALL execute `PreTick`, `Tick`, and `PostTick` across subsystems in deterministic order sorted by `(phase, order, name)`.

#### Scenario: Pose, Effect, and Presentation subsystems tick in deterministic same-frame order

- **WHEN** subsystems with `Presentation`, `Effect`, and `Pose` phases are attached to a `World` in arbitrary order and `World::Tick` runs
- **THEN** `World::Tick` executes `Pose` before `Effect` and `Effect` before `Presentation` on every frame so downstream subsystems observe updated transforms on the same frame
