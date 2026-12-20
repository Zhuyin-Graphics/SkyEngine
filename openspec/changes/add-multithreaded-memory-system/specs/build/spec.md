## ADDED Requirements

### Requirement: Process-Wide SkyMemory Anchor & Target-Unique Operator New Module Stubs

The build SHALL define a zero-business-dependency `SkyMemory` library target under `engine/core` that compiles as `SHARED` under dynamic module packaging (`SKY_MODULE_PACKAGING=dynamic`, deployed alongside runtime executables and modules) and automatically compiles as `STATIC` under `SKY_MODULE_STATIC` (such as iOS or monolithic static packaging), linked publicly by `Core`. The build SHALL also provide `SKY_OVERRIDE_GLOBAL_NEW` (default `ON`, automatically bypassed under AddressSanitizer): when enabled, `sky_add_exe`, `sky_add_library(SHARED)`, and `sky_add_test` SHALL generate a target-unique translation unit under `${CMAKE_CURRENT_BINARY_DIR}/generated/` defining hidden-visibility global `operator new` / `operator delete` overloads (normal, array, `std::align_val_t`, `nothrow`, and sized delete) that register the owning target's name as its `moduleId` with `SkyMemory` and forward to `SkyMem_Alloc` / `SkyMem_Free`. Each generated stub SHALL belong exclusively to its owning target so `CMakeSourceOwnership` passes with zero exemptions or global bypasses.

#### Scenario: Dynamic vs static SkyMemory packaging and target-unique generated stubs

- **WHEN** the project is configured under dynamic packaging with `SKY_OVERRIDE_GLOBAL_NEW=ON`, under `SKY_MODULE_STATIC`, or with AddressSanitizer enabled
- **THEN** dynamic builds produce one `SHARED` `SkyMemory` anchor and unique hidden-visibility generated stubs per target passing `CMakeSourceOwnership`, static builds compile `SkyMemory` as `STATIC` with no extra shared library, and ASan builds automatically bypass global `operator new`/`delete` stub injection
