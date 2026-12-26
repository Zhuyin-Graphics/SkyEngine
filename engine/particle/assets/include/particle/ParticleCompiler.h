#pragma once

#include <particle/ParticleCompiled.h>

#include <core/math/Curve.h>
#include <core/util/Uuid.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace sky::particle {

    struct ParticleSystemDesc;

    struct ParticleCompileDiagnostic {
        uint32_t      emitterIndex = 0u;
        ParticleStage stage        = ParticleStage::EMITTER_INIT;
        uint32_t      opIndex      = 0u;
        std::string   message;
    };

    struct ParticleCompileResult {
        bool                                   succeeded = false;
        CompiledParticleSystem                 system;
        std::vector<ParticleCompileDiagnostic> diagnostics;
    };

    using ParticleCurveAssetResolver = std::function<bool(const Uuid &assetId, curve::Curve &outCurve, std::string &error)>;

    // Collects unique curveAsset UUIDs referenced by enabled ops without loading curve files.
    void CollectParticleCurveAssetReferences(const ParticleSystemDesc &desc, std::vector<Uuid> &outCurveIds);

    // Resolves any curveAsset references in `desc` via `resolver`, validating channel counts
    // and appending resolved asset UUIDs to `outDependencies`.
    bool ResolveParticleCurveAssets(ParticleSystemDesc               &desc,
                                    const ParticleCurveAssetResolver &resolver,
                                    std::vector<Uuid>                &outDependencies,
                                    std::string                      &error);

    ParticleCompileResult CompileParticleSystem(const ParticleSystemDesc &desc);

} // namespace sky::particle
