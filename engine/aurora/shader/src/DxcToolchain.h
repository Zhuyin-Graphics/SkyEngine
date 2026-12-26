//
// Windows DXC/DXIL downstream compiler library pinning and fingerprinting.
//

#pragma once

#include <cstdint>

namespace slang {
    struct IGlobalSession;
}

namespace sky::aurora {

    // Caller must hold GetSlangGlobalSessionMutex() and pass a non-null globalSession.
    bool EnsureDxcLibrariesPinned(slang::IGlobalSession *globalSession, uint64_t &outFingerprint);

    // Configures the pinned DXC directory on an isolated worker IGlobalSession (caller holds no lock).
    bool ConfigureWorkerDxcPath(slang::IGlobalSession *workerGlobalSession);

} // namespace sky::aurora
