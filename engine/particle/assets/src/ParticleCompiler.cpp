#include <particle/ParticleCompiler.h>

#include <core/math/MathUtil.h>
#include <core/math/Quaternion.h>
#include <particle/ParticleState.h>
#include <particle/ParticleSystemDesc.h>

#include <algorithm>
#include <cmath>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <variant>

namespace sky::particle {
    namespace {
        constexpr float kDegToRad = 3.14159265358979323846f / 180.f;

        Matrix4 BuildLocalTransform(const Vector3 &offset, const Vector3 &rotationEulerDeg)
        {
            Quaternion q;
            q.FromEulerYZX(rotationEulerDeg);
            Matrix4 m = q.ToMatrix();
            m.m[3][0] = offset.x;
            m.m[3][1] = offset.y;
            m.m[3][2] = offset.z;
            m.m[3][3] = 1.f;
            return m;
        }

        Vector3 SafeNormalize(const Vector3 &v, const Vector3 &fallback) noexcept
        {
            const float lenSq = v.x * v.x + v.y * v.y + v.z * v.z;
            if (!(lenSq > 1e-12f) || !std::isfinite(lenSq))
                return fallback;
            const float inv = 1.f / std::sqrt(lenSq);
            return {v.x * inv, v.y * inv, v.z * inv};
        }

        struct LutBaker {
            ParticleLutAtlas &atlas;
            uint32_t          scalarRow     = INVALID_PARTICLE_SLOT;
            uint32_t          scalarChannel = 4u;

            explicit LutBaker(ParticleLutAtlas &target) : atlas(target)
            {
                atlas.width    = PARTICLE_LUT_WIDTH;
                atlas.rowCount = 0u;
                atlas.texels.clear();
            }

            uint32_t AllocateRow()
            {
                const uint32_t row = atlas.rowCount++;
                atlas.texels.resize(static_cast<size_t>(atlas.rowCount) * atlas.width, Vector4{0.f, 0.f, 0.f, 0.f});
                return row;
            }

            std::pair<uint32_t, uint32_t> BakeScalarCurve(const curve::Curve &curve)
            {
                if (scalarChannel >= 4u) {
                    scalarRow     = AllocateRow();
                    scalarChannel = 0u;
                }
                const uint32_t row = scalarRow;
                const uint32_t ch  = scalarChannel++;
                const float    inv = atlas.width > 1u ? 1.f / static_cast<float>(atlas.width - 1u) : 0.f;
                for (uint32_t i = 0; i < atlas.width; ++i) {
                    const float t                                                   = static_cast<float>(i) * inv;
                    atlas.texels[static_cast<size_t>(row) * atlas.width + i].v[ch] = EvaluateScalarCurve(curve, t);
                }
                return {row, ch};
            }

            uint32_t BakeColorCurve(const curve::Curve &gradient)
            {
                const uint32_t row = AllocateRow();
                const float    inv = atlas.width > 1u ? 1.f / static_cast<float>(atlas.width - 1u) : 0.f;
                for (uint32_t i = 0; i < atlas.width; ++i) {
                    const Color c                                            = EvaluateColorCurve(gradient, static_cast<float>(i) * inv);
                    atlas.texels[static_cast<size_t>(row) * atlas.width + i] = Vector4{c.r, c.g, c.b, c.a};
                }
                return row;
            }
        };

        uint32_t FindUserParamIndex(const std::vector<ParticleUserParamDesc> &params, const Name &name, ParticleUserParamType expectedType)
        {
            for (uint32_t i = 0; i < params.size(); ++i) {
                if (params[i].name == name)
                    return params[i].type == expectedType ? i : INVALID_PARTICLE_SLOT;
            }
            return INVALID_PARTICLE_SLOT;
        }

        uint32_t SpaceFlag(ParticleSimSpace space) noexcept
        {
            return space == ParticleSimSpace::WORLD ? GPU_OP_FLAG_WORLD_SPACE : 0u;
        }

        template <typename DescT, typename Fn>
        bool VisitParticleCurveRefs(DescT &desc, Fn &&visitRef)
        {
            auto visitFloat = [&](auto &p) -> bool { return p.mode != ParticleParamMode::CURVE || visitRef(p.curve, p.curveAsset, 1u); };
            auto visitVec3  = [&](auto &p) -> bool { return p.mode != ParticleParamMode::CURVE || visitRef(p.curve, p.curveAsset, 3u); };
            auto visitColor = [&](auto &p) -> bool { return p.mode != ParticleColorParamMode::GRADIENT || visitRef(p.gradient, p.curveAsset, 4u); };
            auto visitOps   = [&](auto &ops) -> bool {
                for (auto &node : ops) {
                    if (!node.enabled)
                        continue;
                    bool ok = true;
                    std::visit(
                        [&](auto &cfg) {
                            using T = std::decay_t<decltype(cfg)>;
                            if constexpr (std::is_same_v<T, SpawnRateOp>) {
                                ok = visitFloat(cfg.rate);
                            } else if constexpr (std::is_same_v<T, SpawnPerUnitOp>) {
                                ok = visitFloat(cfg.ratePerMeter);
                            } else if constexpr (std::is_same_v<T, EmitterRateScaleOp>) {
                                ok = visitFloat(cfg.rateScale);
                            } else if constexpr (std::is_same_v<T, InitAttributesOp>) {
                                ok = visitFloat(cfg.lifetime) && visitFloat(cfg.mass) && visitFloat(cfg.size) && visitColor(cfg.color) &&
                                     visitFloat(cfg.rotation) && visitFloat(cfg.angularVelocity) && visitFloat(cfg.initialSubUv);
                            } else if constexpr (std::is_same_v<T, SpawnShapeRingOp>) {
                                ok = visitFloat(cfg.radiusScale);
                            } else if constexpr (std::is_same_v<T, InitVelocityLinearOp>) {
                                ok = visitVec3(cfg.velocity);
                            } else if constexpr (std::is_same_v<T, InitVelocityRadialOp> || std::is_same_v<T, InitVelocityConeOp>) {
                                ok = visitFloat(cfg.speed);
                            } else if constexpr (std::is_same_v<T, InitVelocityTangentialOp>) {
                                ok = visitFloat(cfg.tangentialSpeed) && visitFloat(cfg.radialSpeed) && visitFloat(cfg.axialSpeed);
                            } else if constexpr (std::is_same_v<T, GravityForceOp> || std::is_same_v<T, AccelerationForceOp>) {
                                ok = visitVec3(cfg.acceleration) && visitFloat(cfg.strength);
                            } else if constexpr (std::is_same_v<T, WindForceOp>) {
                                ok = visitVec3(cfg.velocity) && visitFloat(cfg.strength);
                            } else if constexpr (std::is_same_v<T, PointAttractorForceOp>) {
                                ok = visitFloat(cfg.strength);
                            } else if constexpr (std::is_same_v<T, VortexForceOp>) {
                                ok = visitFloat(cfg.tangentialStrength) && visitFloat(cfg.radialPull);
                            } else if constexpr (std::is_same_v<T, CurlNoiseForceOp>) {
                                ok = visitFloat(cfg.amplitude);
                            } else if constexpr (std::is_same_v<T, RadialSpringForceOp>) {
                                ok = visitFloat(cfg.targetRadius) && visitFloat(cfg.stiffness);
                            } else if constexpr (std::is_same_v<T, SolveForcesOp>) {
                                ok = visitFloat(cfg.linearDrag);
                            } else if constexpr (std::is_same_v<T, SizeOverLifeOp> || std::is_same_v<T, RotationOverLifeOp> ||
                                                 std::is_same_v<T, VelocityScaleOverLifeOp>) {
                                ok = visitRef(cfg.curve, cfg.curveAsset, 1u);
                            } else if constexpr (std::is_same_v<T, ColorOverLifeOp> || std::is_same_v<T, ColorBySpeedOp>) {
                                ok = visitRef(cfg.gradient, cfg.curveAsset, 4u);
                            } else if constexpr (std::is_same_v<T, SubUvAnimationOp>) {
                                if (cfg.mode == ParticleSubUvMode::CURVE)
                                    ok = visitRef(cfg.frameCurve, cfg.curveAsset, 1u);
                            }
                        },
                        node.payload);
                    if (!ok)
                        return false;
                }
                return true;
            };
            for (auto &em : desc.emitters) {
                if (!visitOps(em.emitterUpdate) || !visitOps(em.particleSpawn) || !visitOps(em.solverUpdate))
                    return false;
            }
            return true;
        }
    } // namespace

    void CollectParticleCurveAssetReferences(const ParticleSystemDesc &desc, std::vector<Uuid> &outCurveIds)
    {
        (void)VisitParticleCurveRefs(desc, [&](const curve::Curve &, const Uuid &assetId, uint32_t) -> bool {
            if (assetId && std::find(outCurveIds.begin(), outCurveIds.end(), assetId) == outCurveIds.end()) {
                outCurveIds.push_back(assetId);
            }
            return true;
        });
    }

    bool ResolveParticleCurveAssets(ParticleSystemDesc               &desc,
                                    const ParticleCurveAssetResolver &resolver,
                                    std::vector<Uuid>                &outDependencies,
                                    std::string                      &error)
    {
        error.clear();
        return VisitParticleCurveRefs(desc, [&](curve::Curve &target, const Uuid &assetId, uint32_t expectedChannels) -> bool {
            if (!assetId)
                return true;
            if (!resolver) {
                error = "Curve asset resolver unavailable for " + assetId.ToString();
                return false;
            }
            curve::Curve loaded;
            if (!resolver(assetId, loaded, error)) {
                if (error.empty())
                    error = "Failed to resolve curve asset " + assetId.ToString();
                return false;
            }
            if (!ValidateParticleCurve(loaded, expectedChannels, false, error))
                return false;
            target = std::move(loaded);
            if (std::find(outDependencies.begin(), outDependencies.end(), assetId) == outDependencies.end())
                outDependencies.push_back(assetId);
            return true;
        });
    }

    ParticleCompileResult CompileParticleSystem(const ParticleSystemDesc &desc)
    {
        ParticleCompileResult result;
        const auto            addDiag = [&](uint32_t emIdx, ParticleStage st, uint32_t opIdx, std::string msg) {
            result.diagnostics.push_back({emIdx, st, opIdx, std::move(msg)});
        };

        if (desc.schemaVersion != 1u) {
            addDiag(0u, ParticleStage::EMITTER_INIT, 0u, "Unsupported ParticleSystemDesc schemaVersion");
            return result;
        }
        if (!desc.settings.fixedBounds.Valid()) {
            addDiag(0u, ParticleStage::EMITTER_INIT, 0u, "System fixedBounds is invalid");
            return result;
        }
        std::string lodErr;
        if (!ValidateLodPolicy(desc.settings.lod, lodErr)) {
            addDiag(0u, ParticleStage::EMITTER_INIT, 0u, std::move(lodErr));
            return result;
        }
        if (desc.emitters.empty() || desc.emitters.size() > MAX_PARTICLE_EMITTERS) {
            addDiag(0u, ParticleStage::EMITTER_INIT, 0u, "Particle system requires between 1 and 64 emitters");
            return result;
        }
        if (desc.userParameters.size() > MAX_PARTICLE_USER_PARAMETERS) {
            addDiag(0u, ParticleStage::EMITTER_INIT, 0u, "Particle system exceeds maximum user parameters");
            return result;
        }

        std::unordered_set<std::string> seenUserParams;
        for (uint32_t i = 0; i < desc.userParameters.size(); ++i) {
            const auto &up   = desc.userParameters[i];
            const auto  name = up.name.GetStr();
            if (name.empty() || name.size() > 256u || !IsValidParticleEnum(up.type) || !IsFinite(up.floatDefault) ||
                !IsFinite(up.vec3Default) || !IsFinite(up.colorDefault.r) || !IsFinite(up.colorDefault.g) || !IsFinite(up.colorDefault.b) ||
                !IsFinite(up.colorDefault.a)) {
                addDiag(0u, ParticleStage::EMITTER_INIT, i, "Invalid user parameter descriptor");
                continue;
            }
            if (!seenUserParams.emplace(name).second) {
                addDiag(0u, ParticleStage::EMITTER_INIT, i, "Duplicate user parameter name: " + std::string(name));
            }
        }

        result.system.schemaVersion  = desc.schemaVersion;
        result.system.settings       = desc.settings;
        result.system.userParameters = desc.userParameters;

        std::unordered_set<std::string> seenEmitterNames;
        for (uint32_t emIdx = 0; emIdx < desc.emitters.size(); ++emIdx) {
            const auto &em   = desc.emitters[emIdx];
            const auto  name = em.name.GetStr();
            if (name.empty() || name.size() > 256u) {
                addDiag(emIdx, ParticleStage::EMITTER_INIT, 0u, "Emitter name must be non-empty and <= 256 characters");
                continue;
            }
            if (!seenEmitterNames.emplace(name).second) {
                addDiag(emIdx, ParticleStage::EMITTER_INIT, 0u, "Duplicate emitter name: " + std::string(name));
                continue;
            }
            if (!IsValidParticleEnum(em.simTarget) || !IsValidParticleEnum(em.simSpace)) {
                addDiag(emIdx, ParticleStage::EMITTER_INIT, 0u, "Emitter simTarget or simSpace is invalid");
                continue;
            }
            if (em.capacity == 0u || em.capacity > MAX_PARTICLE_CAPACITY) {
                addDiag(emIdx, ParticleStage::EMITTER_INIT, 0u, "Emitter capacity must be in [1, MAX_PARTICLE_CAPACITY]");
                continue;
            }
            if (em.emitterInit.size() > MAX_PARTICLE_OPS_PER_STAGE || em.emitterUpdate.size() > MAX_PARTICLE_OPS_PER_STAGE ||
                em.particleSpawn.size() > MAX_PARTICLE_OPS_PER_STAGE || em.solverUpdate.size() > MAX_PARTICLE_OPS_PER_STAGE) {
                addDiag(emIdx, ParticleStage::EMITTER_INIT, 0u, "Emitter stage exceeds maximum op count");
                continue;
            }
            if (em.particleSpawn.size() + em.solverUpdate.size() > MAX_PARTICLE_OPS_PER_EMITTER) {
                addDiag(emIdx, ParticleStage::SOLVER_UPDATE, 0u, "Emitter exceeds maximum combined spawn/solver op count");
                continue;
            }
            if (em.renderers.size() > MAX_PARTICLE_RENDERERS) {
                addDiag(emIdx, ParticleStage::RENDER, 0u, "Emitter exceeds maximum renderer count");
                continue;
            }

            CompiledEmitterProgram program;
            program.name                = em.name;
            program.enabled             = em.enabled;
            program.simTarget           = em.simTarget;
            program.simSpace            = em.simSpace;
            program.capacity            = em.capacity;
            program.control.localBounds = desc.settings.fixedBounds;
            LutBaker baker(program.lutAtlas);

            const size_t diagCountBefore = result.diagnostics.size();

            // Bind optional FloatParam (USER_PARAM or emitter-age CURVE) into dynamicArena.
            const auto resolveFloatStaticAndBind = [&](const FloatParam &p, ParticleStage st, uint32_t opIdx, uint32_t dynSlot, uint32_t ch,
                                                       uint32_t dynBit, uint32_t &dynMask, float &outMin, float &outMax, bool allowRange) {
                std::string err;
                if (!ValidateFloatParam(p, err)) {
                    addDiag(emIdx, st, opIdx, err);
                    return;
                }
                if (p.mode == ParticleParamMode::CONSTANT) {
                    outMin = outMax = p.constant;
                } else if (p.mode == ParticleParamMode::RANGE) {
                    if (!allowRange) {
                        addDiag(emIdx, st, opIdx, "RANGE mode is not supported on this scalar parameter");
                        return;
                    }
                    outMin = p.min;
                    outMax = p.max;
                } else if (p.mode == ParticleParamMode::USER_PARAM) {
                    const uint32_t idx = FindUserParamIndex(desc.userParameters, p.userParam, ParticleUserParamType::FLOAT);
                    if (idx == INVALID_PARTICLE_SLOT) {
                        addDiag(emIdx, st, opIdx, "Unresolved or mismatched FLOAT user parameter: " + std::string(p.userParam.GetStr()));
                        return;
                    }
                    const float defVal = desc.userParameters[idx].floatDefault * p.scale + p.bias;
                    outMin = outMax = defVal;
                    dynMask |= dynBit;
                    program.dynamicBindings.push_back(
                        {idx, dynSlot, ch, DynamicBindingKind::FLOAT_SCALAR, p.scale, Vector3{p.bias, 0.f, 0.f}});
                } else if (p.mode == ParticleParamMode::CURVE) {
                    if (p.curve.keys.empty()) {
                        addDiag(emIdx, st, opIdx, "CURVE scalar parameter requires at least one key");
                        return;
                    }
                    const auto [row, lutCh] = baker.BakeScalarCurve(p.curve);
                    const float defVal      = EvaluateScalarCurve(p.curve, 0.f);
                    outMin = outMax = defVal;
                    dynMask |= dynBit;
                    program.dynamicBindings.push_back(
                        {INVALID_PARTICLE_SLOT, dynSlot, ch, DynamicBindingKind::CURVE_SCALAR, 1.f, {}, row, lutCh});
                } else {
                    addDiag(emIdx, st, opIdx, "Unsupported scalar parameter mode");
                }
            };

            const auto resolveVec3StaticAndBind = [&](const Vec3Param &p, ParticleStage st, uint32_t opIdx, uint32_t dynSlot, uint32_t dynBit,
                                                uint32_t &dynMask, Vector3 &outMin, Vector3 &outMax, bool allowRange) {
                std::string err;
                if (!ValidateVec3Param(p, err)) {
                    addDiag(emIdx, st, opIdx, err);
                    return;
                }
                if (p.mode == ParticleParamMode::CONSTANT) {
                    outMin = outMax = p.constant;
                } else if (p.mode == ParticleParamMode::RANGE) {
                    if (!allowRange) {
                        addDiag(emIdx, st, opIdx, "RANGE mode is not supported on this vector force parameter");
                        return;
                    }
                    outMin = p.min;
                    outMax = p.max;
                } else if (p.mode == ParticleParamMode::USER_PARAM) {
                    const uint32_t idx = FindUserParamIndex(desc.userParameters, p.userParam, ParticleUserParamType::VEC3);
                    if (idx == INVALID_PARTICLE_SLOT) {
                        addDiag(emIdx, st, opIdx, "Unresolved or mismatched VEC3 user parameter: " + std::string(p.userParam.GetStr()));
                        return;
                    }
                    outMin = outMax = desc.userParameters[idx].vec3Default * p.scale + p.bias;
                    dynMask |= dynBit;
                    program.dynamicBindings.push_back({idx, dynSlot, 0u, DynamicBindingKind::VEC3_XYZ, p.scale, p.bias});
                } else {
                    addDiag(emIdx, st, opIdx, "CURVE mode is not supported on this vector parameter");
                }
            };

            // ---- Stage 1: Emitter Init ----
            for (uint32_t opIdx = 0; opIdx < em.emitterInit.size(); ++opIdx) {
                const auto &node = em.emitterInit[opIdx];
                if (!node.enabled)
                    continue;
                const auto code = GetOpCode(node.payload);
                if (GetOpStage(code) != ParticleStage::EMITTER_INIT) {
                    addDiag(emIdx, ParticleStage::EMITTER_INIT, opIdx, "Op does not belong to EMITTER_INIT stage");
                    continue;
                }
                std::visit(
                    [&](const auto &cfg) {
                        using T = std::decay_t<decltype(cfg)>;
                        if constexpr (std::is_same_v<T, EmitterLifecycleOp>) {
                            if (!IsFinite(cfg.duration) || cfg.duration <= 0.f || !IsFinite(cfg.startDelay) || cfg.startDelay < 0.f ||
                                !IsValidParticleEnum(cfg.loopMode) || (cfg.loopMode == ParticleLoopMode::COUNT && cfg.loopCount == 0u) ||
                                !IsValidParticleEnum(cfg.completionMode)) {
                                addDiag(emIdx, ParticleStage::EMITTER_INIT, opIdx, "EmitterLifecycleOp has invalid values");
                                return;
                            }
                            program.control.duration       = cfg.duration;
                            program.control.startDelay     = cfg.startDelay;
                            program.control.loopMode       = cfg.loopMode;
                            program.control.loopCount      = cfg.loopCount;
                            program.control.completionMode = cfg.completionMode;
                        } else if constexpr (std::is_same_v<T, EmitterWarmupOp>) {
                            if (!IsFinite(cfg.warmupSeconds) || cfg.warmupSeconds < 0.f || cfg.warmupSeconds > MAX_PARTICLE_WARMUP_SECONDS) {
                                addDiag(emIdx, ParticleStage::EMITTER_INIT, opIdx, "EmitterWarmupOp warmupSeconds out of [0, 60]");
                                return;
                            }
                            program.control.warmupSeconds = cfg.warmupSeconds;
                        } else if constexpr (std::is_same_v<T, EmitterSeedOp>) {
                            if (!IsValidParticleEnum(cfg.seedMode)) {
                                addDiag(emIdx, ParticleStage::EMITTER_INIT, opIdx, "EmitterSeedOp seedMode invalid");
                                return;
                            }
                            program.control.seedMode  = cfg.seedMode;
                            program.control.fixedSeed = cfg.fixedSeed;
                        } else if constexpr (std::is_same_v<T, EmitterBoundsOp>) {
                            if (!cfg.localBounds.Valid()) {
                                addDiag(emIdx, ParticleStage::EMITTER_INIT, opIdx, "EmitterBoundsOp localBounds invalid");
                                return;
                            }
                            program.control.localBounds = cfg.localBounds;
                        }
                    },
                    node.payload);
            }

            // ---- Stage 2: Emitter Update ----
            for (uint32_t opIdx = 0; opIdx < em.emitterUpdate.size(); ++opIdx) {
                const auto &node = em.emitterUpdate[opIdx];
                if (!node.enabled)
                    continue;
                const auto code = GetOpCode(node.payload);
                if (GetOpStage(code) != ParticleStage::EMITTER_UPDATE) {
                    addDiag(emIdx, ParticleStage::EMITTER_UPDATE, opIdx, "Op does not belong to EMITTER_UPDATE stage");
                    continue;
                }
                std::visit(
                    [&](const auto &cfg) {
                        using T = std::decay_t<decltype(cfg)>;
                        if constexpr (std::is_same_v<T, SpawnRateOp>) {
                            std::string err;
                            if (!ValidateFloatParam(cfg.rate, err)) {
                                addDiag(emIdx, ParticleStage::EMITTER_UPDATE, opIdx, err);
                                return;
                            }
                            if (cfg.rate.mode == ParticleParamMode::CONSTANT) {
                                if (cfg.rate.constant < 0.f) {
                                    addDiag(emIdx, ParticleStage::EMITTER_UPDATE, opIdx, "SpawnRate must be non-negative");
                                    return;
                                }
                                program.control.spawnRateConstant += cfg.rate.constant;
                            } else if (cfg.rate.mode == ParticleParamMode::CURVE) {
                                if (cfg.rate.curve.keys.empty()) {
                                    addDiag(emIdx, ParticleStage::EMITTER_UPDATE, opIdx, "SpawnRateOp CURVE mode requires resolved curve keys");
                                    return;
                                }
                                const auto [row, ch]               = baker.BakeScalarCurve(cfg.rate.curve);
                                program.control.spawnRateLutRow     = row;
                                program.control.spawnRateLutChannel = ch;
                            } else if (cfg.rate.mode == ParticleParamMode::USER_PARAM) {
                                const uint32_t idx = FindUserParamIndex(desc.userParameters, cfg.rate.userParam, ParticleUserParamType::FLOAT);
                                if (idx == INVALID_PARTICLE_SLOT) {
                                    addDiag(emIdx, ParticleStage::EMITTER_UPDATE, opIdx, "SpawnRateOp references unknown FLOAT user parameter");
                                    return;
                                }
                                program.control.spawnRateUserParamIndex = idx;
                                program.control.spawnRateScale          = cfg.rate.scale;
                                program.control.spawnRateBias           = cfg.rate.bias;
                            } else {
                                addDiag(emIdx, ParticleStage::EMITTER_UPDATE, opIdx, "SpawnRateOp does not support RANGE mode");
                            }
                        } else if constexpr (std::is_same_v<T, SpawnBurstOp>) {
                            if (!IsFinite(cfg.time) || cfg.time < 0.f || cfg.countMin > cfg.countMax || cfg.countMax > MAX_PARTICLE_CAPACITY ||
                                !IsFinite(cfg.interval) || cfg.interval < 0.f || (cfg.interval > 0.f && cfg.interval < 1e-4f) ||
                                !IsFinite(cfg.probability) || cfg.probability < 0.f || cfg.probability > 1.f) {
                                addDiag(emIdx, ParticleStage::EMITTER_UPDATE, opIdx, "SpawnBurstOp has invalid values");
                                return;
                            }
                            program.control.bursts.push_back(
                                {cfg.time, cfg.countMin, cfg.countMax, cfg.cycles, cfg.interval, cfg.probability});
                        } else if constexpr (std::is_same_v<T, SpawnPerUnitOp>) {
                            std::string err;
                            if (!ValidateFloatParam(cfg.ratePerMeter, err) || !IsFinite(cfg.minSpeed) || cfg.minSpeed < 0.f) {
                                addDiag(emIdx, ParticleStage::EMITTER_UPDATE, opIdx, "SpawnPerUnitOp has invalid values");
                                return;
                            }
                            program.control.spawnPerUnitMinSpeed = cfg.minSpeed;
                            if (cfg.ratePerMeter.mode == ParticleParamMode::CONSTANT) {
                                if (cfg.ratePerMeter.constant < 0.f) {
                                    addDiag(emIdx, ParticleStage::EMITTER_UPDATE, opIdx, "SpawnPerUnit rate must be non-negative");
                                    return;
                                }
                                program.control.spawnPerUnitRate += cfg.ratePerMeter.constant;
                            } else if (cfg.ratePerMeter.mode == ParticleParamMode::USER_PARAM) {
                                const uint32_t idx =
                                    FindUserParamIndex(desc.userParameters, cfg.ratePerMeter.userParam, ParticleUserParamType::FLOAT);
                                if (idx == INVALID_PARTICLE_SLOT) {
                                    addDiag(emIdx, ParticleStage::EMITTER_UPDATE, opIdx, "SpawnPerUnitOp references unknown FLOAT user parameter");
                                    return;
                                }
                                program.control.spawnPerUnitUserParamIndex = idx;
                                program.control.spawnPerUnitScale          = cfg.ratePerMeter.scale;
                                program.control.spawnPerUnitBias           = cfg.ratePerMeter.bias;
                            } else {
                                addDiag(emIdx, ParticleStage::EMITTER_UPDATE, opIdx, "SpawnPerUnitOp supports CONSTANT or USER_PARAM only");
                            }
                        } else if constexpr (std::is_same_v<T, EmitterRateScaleOp>) {
                            std::string err;
                            if (!ValidateFloatParam(cfg.rateScale, err)) {
                                addDiag(emIdx, ParticleStage::EMITTER_UPDATE, opIdx, err);
                                return;
                            }
                            if (cfg.rateScale.mode == ParticleParamMode::CONSTANT) {
                                if (cfg.rateScale.constant < 0.f) {
                                    addDiag(emIdx, ParticleStage::EMITTER_UPDATE, opIdx, "EmitterRateScale must be non-negative");
                                    return;
                                }
                                program.control.rateScaleConstant *= cfg.rateScale.constant;
                            } else if (cfg.rateScale.mode == ParticleParamMode::USER_PARAM) {
                                const uint32_t idx = FindUserParamIndex(desc.userParameters, cfg.rateScale.userParam, ParticleUserParamType::FLOAT);
                                if (idx == INVALID_PARTICLE_SLOT) {
                                    addDiag(emIdx, ParticleStage::EMITTER_UPDATE, opIdx, "EmitterRateScaleOp references unknown FLOAT user parameter");
                                    return;
                                }
                                program.control.rateScaleUserParamIndex = idx;
                                program.control.rateScaleScale          = cfg.rateScale.scale;
                                program.control.rateScaleBias           = cfg.rateScale.bias;
                            } else {
                                addDiag(emIdx, ParticleStage::EMITTER_UPDATE, opIdx, "EmitterRateScaleOp supports CONSTANT or USER_PARAM only");
                            }
                        }
                    },
                    node.payload);
            }

            // ---- Stage 3: Particle Spawn (lowers to variable-length GpuStageOp + 16B ParamArena) ----
            program.spawnOpOffset = static_cast<uint32_t>(program.opStream.size());
            for (uint32_t opIdx = 0; opIdx < em.particleSpawn.size(); ++opIdx) {
                const auto &node = em.particleSpawn[opIdx];
                if (!node.enabled)
                    continue;
                const auto code = GetOpCode(node.payload);
                if (GetOpStage(code) != ParticleStage::PARTICLE_SPAWN) {
                    addDiag(emIdx, ParticleStage::PARTICLE_SPAWN, opIdx, "Op does not belong to PARTICLE_SPAWN stage");
                    continue;
                }
                std::visit(
                    [&](const auto &cfg) {
                        using T = std::decay_t<decltype(cfg)>;
                        GpuStageOp gpuOp;
                        gpuOp.opCode = static_cast<uint32_t>(code);

                        if constexpr (std::is_same_v<T, InitAttributesOp>) {
                            GpuInitAttributesParams p;
                            const uint32_t          candSlot = program.dynamicFloat4Count;
                            uint32_t                dynMask  = 0u;
                            resolveFloatStaticAndBind(cfg.lifetime, ParticleStage::PARTICLE_SPAWN, opIdx, candSlot, 0u, 1u, dynMask,
                                                      p.lifetimeSizeRange.x, p.lifetimeSizeRange.y, true);
                            resolveFloatStaticAndBind(cfg.mass, ParticleStage::PARTICLE_SPAWN, opIdx, candSlot, 1u, 2u, dynMask,
                                                      p.massSubUvRange.x, p.massSubUvRange.y, true);
                            resolveFloatStaticAndBind(cfg.size, ParticleStage::PARTICLE_SPAWN, opIdx, candSlot, 2u, 4u, dynMask,
                                                      p.lifetimeSizeRange.z, p.lifetimeSizeRange.w, true);
                            std::string err;
                            if (!ValidateFloatParam(cfg.rotation, err) || !ValidateFloatParam(cfg.angularVelocity, err) ||
                                !ValidateFloatParam(cfg.initialSubUv, err) || !ValidateColorParam(cfg.color, err) || !IsFinite(cfg.sizeScale2D) ||
                                cfg.sizeScale2D.x < 0.f || cfg.sizeScale2D.y < 0.f) {
                                addDiag(emIdx, ParticleStage::PARTICLE_SPAWN, opIdx, err.empty() ? "InitAttributesOp invalid parameter" : err);
                                return;
                            }
                            if (p.lifetimeSizeRange.x <= 0.f || p.massSubUvRange.x <= 0.f || p.lifetimeSizeRange.z < 0.f) {
                                addDiag(emIdx, ParticleStage::PARTICLE_SPAWN, opIdx, "InitAttributesOp lifetime/mass must be > 0 and size >= 0");
                                return;
                            }
                            const auto readSimpleRange = [&](const FloatParam &fp, float &mn, float &mx) {
                                if (fp.mode == ParticleParamMode::CONSTANT) {
                                    mn = mx = fp.constant;
                                } else if (fp.mode == ParticleParamMode::RANGE) {
                                    mn = fp.min;
                                    mx = fp.max;
                                } else {
                                    addDiag(emIdx, ParticleStage::PARTICLE_SPAWN, opIdx,
                                            "InitAttributesOp rotation/angularVelocity/initialSubUv support CONSTANT or RANGE only");
                                }
                            };
                            readSimpleRange(cfg.rotation, p.rotAngVelRange.x, p.rotAngVelRange.y);
                            readSimpleRange(cfg.angularVelocity, p.rotAngVelRange.z, p.rotAngVelRange.w);
                            readSimpleRange(cfg.initialSubUv, p.massSubUvRange.z, p.massSubUvRange.w);
                            p.sizeScale2DAndColorLut.x = cfg.sizeScale2D.x;
                            p.sizeScale2DAndColorLut.y = cfg.sizeScale2D.y;
                            p.sizeScale2DAndColorLut.w = static_cast<float>(static_cast<uint32_t>(cfg.color.mode));

                            if (cfg.color.mode == ParticleColorParamMode::CONSTANT) {
                                p.colorMin = p.colorMax = {cfg.color.constant.r, cfg.color.constant.g, cfg.color.constant.b, cfg.color.constant.a};
                            } else if (cfg.color.mode == ParticleColorParamMode::RANDOM_BETWEEN) {
                                p.colorMin = {cfg.color.min.r, cfg.color.min.g, cfg.color.min.b, cfg.color.min.a};
                                p.colorMax = {cfg.color.max.r, cfg.color.max.g, cfg.color.max.b, cfg.color.max.a};
                            } else if (cfg.color.mode == ParticleColorParamMode::GRADIENT) {
                                if (cfg.color.gradient.keys.empty()) {
                                    addDiag(emIdx, ParticleStage::PARTICLE_SPAWN, opIdx, "InitAttributesOp GRADIENT mode requires resolved curve keys");
                                    return;
                                }
                                const uint32_t row         = baker.BakeColorCurve(cfg.color.gradient);
                                p.sizeScale2DAndColorLut.z = static_cast<float>(row);
                            } else if (cfg.color.mode == ParticleColorParamMode::USER_PARAM) {
                                const uint32_t idx = FindUserParamIndex(desc.userParameters, cfg.color.userParam, ParticleUserParamType::COLOR);
                                if (idx == INVALID_PARTICLE_SLOT) {
                                    addDiag(emIdx, ParticleStage::PARTICLE_SPAWN, opIdx, "InitAttributesOp references unknown COLOR user parameter");
                                    return;
                                }
                                const Color c = desc.userParameters[idx].colorDefault;
                                p.colorMin = p.colorMax = {c.r, c.g, c.b, c.a};
                                dynMask |= 8u;
                                program.dynamicBindings.push_back({idx, candSlot + 1u, 0u, DynamicBindingKind::COLOR_RGBA, 1.f, {}});
                            }
                            if (cfg.randomSubUvCell)
                                gpuOp.flags |= GPU_OP_FLAG_RANDOM_SUB_UV;
                            if (dynMask != 0u) {
                                gpuOp.dynamicSlot = candSlot;
                                gpuOp.flags |= (dynMask << GPU_OP_DYN_MASK_SHIFT);
                                program.dynamicFloat4Count += (dynMask & 8u) ? 2u : 1u;
                            }
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, SpawnShapePointOp>) {
                            if (!IsFinite(cfg.offset)) {
                                addDiag(emIdx, ParticleStage::PARTICLE_SPAWN, opIdx, "SpawnShapePointOp offset non-finite");
                                return;
                            }
                            GpuShapePointParams p{{cfg.offset.x, cfg.offset.y, cfg.offset.z, 0.f}};
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, SpawnShapeBoxOp>) {
                            if (!IsFinite(cfg.offset) || !IsFinite(cfg.rotationEuler) || !IsFinite(cfg.halfExtent) || cfg.halfExtent.x < 0.f ||
                                cfg.halfExtent.y < 0.f || cfg.halfExtent.z < 0.f) {
                                addDiag(emIdx, ParticleStage::PARTICLE_SPAWN, opIdx, "SpawnShapeBoxOp invalid values");
                                return;
                            }
                            GpuShapeBoxParams p{BuildLocalTransform(cfg.offset, cfg.rotationEuler),
                                                {cfg.halfExtent.x, cfg.halfExtent.y, cfg.halfExtent.z, 0.f}};
                            if (cfg.surfaceOnly)
                                gpuOp.flags |= GPU_OP_FLAG_SURFACE_ONLY;
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, SpawnShapeSphereOp>) {
                            if (!IsFinite(cfg.offset) || !IsFinite(cfg.radius) || cfg.radius < 0.f || !IsFinite(cfg.shellThickness) ||
                                cfg.shellThickness < 0.f || cfg.shellThickness > 1.f) {
                                addDiag(emIdx, ParticleStage::PARTICLE_SPAWN, opIdx, "SpawnShapeSphereOp invalid values");
                                return;
                            }
                            GpuShapeSphereParams p{{cfg.offset.x, cfg.offset.y, cfg.offset.z, cfg.radius}, {cfg.shellThickness, 0.f, 0.f, 0.f}};
                            if (cfg.surfaceOnly)
                                gpuOp.flags |= GPU_OP_FLAG_SURFACE_ONLY;
                            if (cfg.hemisphere)
                                gpuOp.flags |= GPU_OP_FLAG_HEMISPHERE;
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, SpawnShapeConeOp>) {
                            if (!IsFinite(cfg.offset) || !IsFinite(cfg.rotationEuler) || !IsFinite(cfg.radius) || cfg.radius < 0.f ||
                                !IsFinite(cfg.coneAngleDeg) || cfg.coneAngleDeg < 0.f || cfg.coneAngleDeg > 89.5f || !IsFinite(cfg.height) ||
                                cfg.height < 0.f) {
                                addDiag(emIdx, ParticleStage::PARTICLE_SPAWN, opIdx, "SpawnShapeConeOp invalid values");
                                return;
                            }
                            GpuShapeConeParams p{BuildLocalTransform(cfg.offset, cfg.rotationEuler),
                                                 {cfg.radius, cfg.coneAngleDeg * kDegToRad, cfg.height, 0.f}};
                            if (cfg.surfaceOnly)
                                gpuOp.flags |= GPU_OP_FLAG_SURFACE_ONLY;
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, SpawnShapeCylinderOp>) {
                            if (!IsFinite(cfg.offset) || !IsFinite(cfg.rotationEuler) || !IsFinite(cfg.radius) || cfg.radius < 0.f ||
                                !IsFinite(cfg.height) || cfg.height < 0.f) {
                                addDiag(emIdx, ParticleStage::PARTICLE_SPAWN, opIdx, "SpawnShapeCylinderOp invalid values");
                                return;
                            }
                            GpuShapeCylinderParams p{BuildLocalTransform(cfg.offset, cfg.rotationEuler), {cfg.radius, cfg.height, 0.f, 0.f}};
                            if (cfg.surfaceOnly)
                                gpuOp.flags |= GPU_OP_FLAG_SURFACE_ONLY;
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, SpawnShapeRingOp>) {
                            if (!IsFinite(cfg.offset) || !IsFinite(cfg.rotationEuler) || !IsFinite(cfg.innerRadius) || !IsFinite(cfg.outerRadius) ||
                                cfg.innerRadius < 0.f || cfg.outerRadius < cfg.innerRadius || !IsFinite(cfg.arcAngleDeg) || cfg.arcAngleDeg <= 0.f ||
                                cfg.arcAngleDeg > 360.f || !IsFinite(cfg.startAngleDeg) || !IsValidParticleEnum(cfg.distribution)) {
                                addDiag(emIdx, ParticleStage::PARTICLE_SPAWN, opIdx, "SpawnShapeRingOp invalid values");
                                return;
                            }
                            float          rMin = 1.f, rMax = 1.f;
                            const uint32_t candSlot = program.dynamicFloat4Count;
                            uint32_t       dynMask  = 0u;
                            resolveFloatStaticAndBind(cfg.radiusScale, ParticleStage::PARTICLE_SPAWN, opIdx, candSlot, 0u, 1u, dynMask, rMin, rMax,
                                                      false);
                            if (rMin < 0.f || rMax < 0.f) {
                                addDiag(emIdx, ParticleStage::PARTICLE_SPAWN, opIdx, "SpawnShapeRingOp radiusScale must be non-negative");
                                return;
                            }
                            GpuShapeRingParams p{BuildLocalTransform(cfg.offset, cfg.rotationEuler),
                                                 {cfg.innerRadius, cfg.outerRadius, cfg.startAngleDeg * kDegToRad, cfg.arcAngleDeg * kDegToRad},
                                                 {rMin, static_cast<float>(static_cast<uint32_t>(cfg.distribution)), 0.f, 0.f}};
                            if (dynMask != 0u) {
                                gpuOp.dynamicSlot = candSlot;
                                gpuOp.flags |= (dynMask << GPU_OP_DYN_MASK_SHIFT);
                                ++program.dynamicFloat4Count;
                            }
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, SpawnShapeLineOp>) {
                            if (!IsFinite(cfg.start) || !IsFinite(cfg.end)) {
                                addDiag(emIdx, ParticleStage::PARTICLE_SPAWN, opIdx, "SpawnShapeLineOp non-finite endpoints");
                                return;
                            }
                            GpuShapeLineParams p{{cfg.start.x, cfg.start.y, cfg.start.z, 0.f}, {cfg.end.x, cfg.end.y, cfg.end.z, 0.f}};
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, SpawnShapeTorusOp>) {
                            if (!IsFinite(cfg.offset) || !IsFinite(cfg.rotationEuler) || !IsFinite(cfg.majorRadius) || cfg.majorRadius < 0.f ||
                                !IsFinite(cfg.minorRadius) || cfg.minorRadius < 0.f || !IsFinite(cfg.arcAngleDeg) || cfg.arcAngleDeg <= 0.f ||
                                cfg.arcAngleDeg > 360.f) {
                                addDiag(emIdx, ParticleStage::PARTICLE_SPAWN, opIdx, "SpawnShapeTorusOp invalid values");
                                return;
                            }
                            GpuShapeTorusParams p{BuildLocalTransform(cfg.offset, cfg.rotationEuler),
                                                  {cfg.majorRadius, cfg.minorRadius, cfg.arcAngleDeg * kDegToRad, 0.f}};
                            if (cfg.surfaceOnly)
                                gpuOp.flags |= GPU_OP_FLAG_SURFACE_ONLY;
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, InitVelocityLinearOp>) {
                            Vector3        mn{}, mx{};
                            const uint32_t candSlot = program.dynamicFloat4Count;
                            uint32_t       dynMask  = 0u;
                            resolveVec3StaticAndBind(cfg.velocity, ParticleStage::PARTICLE_SPAWN, opIdx, candSlot, 1u, dynMask, mn, mx, true);
                            GpuVelocityLinearParams p{{mn.x, mn.y, mn.z, cfg.velocity.mode == ParticleParamMode::RANGE ? 1.f : 0.f},
                                                      {mx.x, mx.y, mx.z, 0.f}};
                            if (dynMask != 0u) {
                                gpuOp.dynamicSlot = candSlot;
                                gpuOp.flags |= (dynMask << GPU_OP_DYN_MASK_SHIFT);
                                ++program.dynamicFloat4Count;
                            }
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, InitVelocityRadialOp>) {
                            if (!IsFinite(cfg.originOffset)) {
                                addDiag(emIdx, ParticleStage::PARTICLE_SPAWN, opIdx, "InitVelocityRadialOp originOffset non-finite");
                                return;
                            }
                            float          sMin = 0.f, sMax = 0.f;
                            const uint32_t candSlot = program.dynamicFloat4Count;
                            uint32_t       dynMask  = 0u;
                            resolveFloatStaticAndBind(cfg.speed, ParticleStage::PARTICLE_SPAWN, opIdx, candSlot, 3u, 2u, dynMask, sMin, sMax, true);
                            GpuVelocityRadialParams p{{cfg.originOffset.x, cfg.originOffset.y, cfg.originOffset.z, sMin}, {sMax, 0.f, 0.f, 0.f}};
                            if (dynMask != 0u) {
                                gpuOp.dynamicSlot = candSlot;
                                gpuOp.flags |= (dynMask << GPU_OP_DYN_MASK_SHIFT);
                                ++program.dynamicFloat4Count;
                            }
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, InitVelocityConeOp>) {
                            if (!IsFinite(cfg.axis) || !IsFinite(cfg.coneAngleDeg) || cfg.coneAngleDeg < 0.f || cfg.coneAngleDeg > 180.f) {
                                addDiag(emIdx, ParticleStage::PARTICLE_SPAWN, opIdx, "InitVelocityConeOp invalid axis or angle");
                                return;
                            }
                            float          sMin = 0.f, sMax = 0.f;
                            const uint32_t candSlot = program.dynamicFloat4Count;
                            uint32_t       dynMask  = 0u;
                            resolveFloatStaticAndBind(cfg.speed, ParticleStage::PARTICLE_SPAWN, opIdx, candSlot, 3u, 2u, dynMask, sMin, sMax, true);
                            const Vector3         axis = SafeNormalize(cfg.axis, {0.f, 1.f, 0.f});
                            GpuVelocityConeParams p{{axis.x, axis.y, axis.z, cfg.coneAngleDeg * kDegToRad}, {sMin, sMax, 0.f, 0.f}};
                            if (dynMask != 0u) {
                                gpuOp.dynamicSlot = candSlot;
                                gpuOp.flags |= (dynMask << GPU_OP_DYN_MASK_SHIFT);
                                ++program.dynamicFloat4Count;
                            }
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, InheritEmitterVelocityOp>) {
                            if (!IsFinite(cfg.ratio) || cfg.ratio < 0.f || cfg.ratio > 10.f) {
                                addDiag(emIdx, ParticleStage::PARTICLE_SPAWN, opIdx, "InheritEmitterVelocityOp ratio out of [0, 10]");
                                return;
                            }
                            GpuInheritVelocityParams p{{cfg.ratio, 0.f, 0.f, 0.f}};
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, InitVelocityTangentialOp>) {
                            if (!IsFinite(cfg.origin) || !IsFinite(cfg.axis)) {
                                addDiag(emIdx, ParticleStage::PARTICLE_SPAWN, opIdx, "InitVelocityTangentialOp non-finite origin or axis");
                                return;
                            }
                            float          tMin = 0.f, tMax = 0.f, rMin = 0.f, rMax = 0.f, aMin = 0.f, aMax = 0.f;
                            const uint32_t candSlot = program.dynamicFloat4Count;
                            uint32_t       dynMask  = 0u;
                            resolveFloatStaticAndBind(cfg.tangentialSpeed, ParticleStage::PARTICLE_SPAWN, opIdx, candSlot, 0u, 1u, dynMask, tMin,
                                                      tMax, true);
                            resolveFloatStaticAndBind(cfg.radialSpeed, ParticleStage::PARTICLE_SPAWN, opIdx, candSlot, 1u, 2u, dynMask, rMin, rMax,
                                                      true);
                            resolveFloatStaticAndBind(cfg.axialSpeed, ParticleStage::PARTICLE_SPAWN, opIdx, candSlot, 2u, 4u, dynMask, aMin, aMax,
                                                      true);
                            const Vector3               axis = SafeNormalize(cfg.axis, {0.f, 1.f, 0.f});
                            GpuVelocityTangentialParams p{{cfg.origin.x, cfg.origin.y, cfg.origin.z, tMin},
                                                          {axis.x, axis.y, axis.z, tMax},
                                                          {rMin, rMax, aMin, aMax}};
                            if (dynMask != 0u) {
                                gpuOp.dynamicSlot = candSlot;
                                gpuOp.flags |= (dynMask << GPU_OP_DYN_MASK_SHIFT);
                                ++program.dynamicFloat4Count;
                            }
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        }
                    },
                    node.payload);
            }
            program.spawnOpCount = static_cast<uint32_t>(program.opStream.size()) - program.spawnOpOffset;

            // ---- Stage 4: Solver Update (variable-length op stream, zero fixed force/constraint limits) ----
            program.solverOpOffset = static_cast<uint32_t>(program.opStream.size());
            bool solverResetsColor = false;
            bool solverResetsSize  = false;
            for (uint32_t opIdx = 0; opIdx < em.solverUpdate.size(); ++opIdx) {
                const auto &node = em.solverUpdate[opIdx];
                if (!node.enabled)
                    continue;
                const auto code = GetOpCode(node.payload);
                if (GetOpStage(code) != ParticleStage::SOLVER_UPDATE) {
                    addDiag(emIdx, ParticleStage::SOLVER_UPDATE, opIdx, "Op does not belong to SOLVER_UPDATE stage");
                    continue;
                }
                std::visit(
                    [&](const auto &cfg) {
                        using T = std::decay_t<decltype(cfg)>;
                        GpuStageOp gpuOp;
                        gpuOp.opCode = static_cast<uint32_t>(code);

                        if constexpr (std::is_same_v<T, GravityForceOp> || std::is_same_v<T, WindForceOp> ||
                                      std::is_same_v<T, AccelerationForceOp>) {
                            if (!IsValidParticleEnum(cfg.space)) {
                                addDiag(emIdx, ParticleStage::SOLVER_UPDATE, opIdx, "Force op space invalid");
                                return;
                            }
                            const auto    &vecParam = [&]() -> const Vec3Param & {
                                if constexpr (std::is_same_v<T, WindForceOp>)
                                    return cfg.velocity;
                                else
                                    return cfg.acceleration;
                            }();
                            Vector3        vMin{}, vMax{};
                            float          sMin = 1.f, sMax = 1.f;
                            const uint32_t candSlot = program.dynamicFloat4Count;
                            uint32_t       dynMask  = 0u;
                            resolveVec3StaticAndBind(vecParam, ParticleStage::SOLVER_UPDATE, opIdx, candSlot, 1u, dynMask, vMin, vMax, false);
                            resolveFloatStaticAndBind(cfg.strength, ParticleStage::SOLVER_UPDATE, opIdx, candSlot, 3u, 2u, dynMask, sMin, sMax,
                                                      false);
                            GpuVectorForceParams p{{vMin.x, vMin.y, vMin.z, sMin}};
                            gpuOp.flags |= SpaceFlag(cfg.space);
                            if (dynMask != 0u) {
                                gpuOp.dynamicSlot = candSlot;
                                gpuOp.flags |= (dynMask << GPU_OP_DYN_MASK_SHIFT);
                                ++program.dynamicFloat4Count;
                            }
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, PointAttractorForceOp>) {
                            if (!IsValidParticleEnum(cfg.space) || !IsFinite(cfg.center) || !IsFinite(cfg.radius) || cfg.radius <= 0.f ||
                                !IsFinite(cfg.falloff) || cfg.falloff < 0.f || !IsFinite(cfg.killRadius) || cfg.killRadius < 0.f) {
                                addDiag(emIdx, ParticleStage::SOLVER_UPDATE, opIdx, "PointAttractorForceOp invalid values");
                                return;
                            }
                            float          sMin = 0.f, sMax = 0.f;
                            const uint32_t candSlot = program.dynamicFloat4Count;
                            uint32_t       dynMask  = 0u;
                            resolveFloatStaticAndBind(cfg.strength, ParticleStage::SOLVER_UPDATE, opIdx, candSlot, 3u, 2u, dynMask, sMin, sMax,
                                                      false);
                            GpuPointAttractorParams p{{cfg.center.x, cfg.center.y, cfg.center.z, cfg.radius},
                                                      {cfg.falloff, cfg.killRadius, sMin, 0.f}};
                            gpuOp.flags |= SpaceFlag(cfg.space);
                            if (dynMask != 0u) {
                                gpuOp.dynamicSlot = candSlot;
                                gpuOp.flags |= (dynMask << GPU_OP_DYN_MASK_SHIFT);
                                ++program.dynamicFloat4Count;
                            }
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, VortexForceOp>) {
                            if (!IsValidParticleEnum(cfg.space) || !IsFinite(cfg.origin) || !IsFinite(cfg.axis) || !IsFinite(cfg.radius) ||
                                cfg.radius <= 0.f) {
                                addDiag(emIdx, ParticleStage::SOLVER_UPDATE, opIdx, "VortexForceOp invalid values");
                                return;
                            }
                            float          tMin = 0.f, tMax = 0.f, rMin = 0.f, rMax = 0.f;
                            const uint32_t candSlot = program.dynamicFloat4Count;
                            uint32_t       dynMask  = 0u;
                            resolveFloatStaticAndBind(cfg.tangentialStrength, ParticleStage::SOLVER_UPDATE, opIdx, candSlot, 0u, 1u, dynMask, tMin,
                                                      tMax, false);
                            resolveFloatStaticAndBind(cfg.radialPull, ParticleStage::SOLVER_UPDATE, opIdx, candSlot, 1u, 2u, dynMask, rMin, rMax,
                                                      false);
                            const Vector3   axis = SafeNormalize(cfg.axis, {0.f, 1.f, 0.f});
                            GpuVortexParams p{{cfg.origin.x, cfg.origin.y, cfg.origin.z, cfg.radius},
                                              {axis.x, axis.y, axis.z, tMin},
                                              {rMin, 0.f, 0.f, 0.f}};
                            gpuOp.flags |= SpaceFlag(cfg.space);
                            if (dynMask != 0u) {
                                gpuOp.dynamicSlot = candSlot;
                                gpuOp.flags |= (dynMask << GPU_OP_DYN_MASK_SHIFT);
                                ++program.dynamicFloat4Count;
                            }
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, CurlNoiseForceOp>) {
                            if (!IsValidParticleEnum(cfg.space) || !IsFinite(cfg.frequency) || cfg.frequency <= 0.f || !IsFinite(cfg.scrollSpeed) ||
                                cfg.octaves < 1u || cfg.octaves > 3u) {
                                addDiag(emIdx, ParticleStage::SOLVER_UPDATE, opIdx, "CurlNoiseForceOp invalid values");
                                return;
                            }
                            float          aMin = 0.f, aMax = 0.f;
                            const uint32_t candSlot = program.dynamicFloat4Count;
                            uint32_t       dynMask  = 0u;
                            resolveFloatStaticAndBind(cfg.amplitude, ParticleStage::SOLVER_UPDATE, opIdx, candSlot, 3u, 2u, dynMask, aMin, aMax,
                                                      false);
                            GpuCurlNoiseParams p{{cfg.frequency, aMin, static_cast<float>(cfg.octaves), 0.f},
                                                 {cfg.scrollSpeed.x, cfg.scrollSpeed.y, cfg.scrollSpeed.z, 0.f}};
                            gpuOp.flags |= SpaceFlag(cfg.space);
                            if (dynMask != 0u) {
                                gpuOp.dynamicSlot = candSlot;
                                gpuOp.flags |= (dynMask << GPU_OP_DYN_MASK_SHIFT);
                                ++program.dynamicFloat4Count;
                            }
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, RadialSpringForceOp>) {
                            if (!IsValidParticleEnum(cfg.space) || !IsFinite(cfg.origin) || !IsFinite(cfg.axis) || !IsFinite(cfg.damping) ||
                                cfg.damping < 0.f || !IsFinite(cfg.axialStiffness) || cfg.axialStiffness < 0.f) {
                                addDiag(emIdx, ParticleStage::SOLVER_UPDATE, opIdx, "RadialSpringForceOp invalid values");
                                return;
                            }
                            float          rMin = 0.f, rMax = 0.f, kMin = 0.f, kMax = 0.f;
                            const uint32_t candSlot = program.dynamicFloat4Count;
                            uint32_t       dynMask  = 0u;
                            resolveFloatStaticAndBind(cfg.targetRadius, ParticleStage::SOLVER_UPDATE, opIdx, candSlot, 0u, 1u, dynMask, rMin, rMax,
                                                      false);
                            resolveFloatStaticAndBind(cfg.stiffness, ParticleStage::SOLVER_UPDATE, opIdx, candSlot, 1u, 2u, dynMask, kMin, kMax,
                                                      false);
                            if (rMin < 0.f || kMin < 0.f) {
                                addDiag(emIdx, ParticleStage::SOLVER_UPDATE, opIdx, "RadialSpringForceOp radius and stiffness must be >= 0");
                                return;
                            }
                            const Vector3         axis = SafeNormalize(cfg.axis, {0.f, 1.f, 0.f});
                            GpuRadialSpringParams p{{cfg.origin.x, cfg.origin.y, cfg.origin.z, rMin},
                                                    {axis.x, axis.y, axis.z, kMin},
                                                    {cfg.damping, cfg.axialStiffness, 0.f, 0.f}};
                            gpuOp.flags |= SpaceFlag(cfg.space) | (cfg.cylindrical ? GPU_OP_FLAG_CYLINDRICAL : 0u);
                            if (dynMask != 0u) {
                                gpuOp.dynamicSlot = candSlot;
                                gpuOp.flags |= (dynMask << GPU_OP_DYN_MASK_SHIFT);
                                ++program.dynamicFloat4Count;
                            }
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, SolveForcesOp>) {
                            if (!IsFinite(cfg.quadraticDrag) || cfg.quadraticDrag < 0.f || !IsFinite(cfg.angularDrag) || cfg.angularDrag < 0.f ||
                                !IsFinite(cfg.maxSpeed) || cfg.maxSpeed < 0.f) {
                                addDiag(emIdx, ParticleStage::SOLVER_UPDATE, opIdx, "SolveForcesOp invalid drag or maxSpeed");
                                return;
                            }
                            float          dMin = 0.f, dMax = 0.f;
                            const uint32_t candSlot = program.dynamicFloat4Count;
                            uint32_t       dynMask  = 0u;
                            resolveFloatStaticAndBind(cfg.linearDrag, ParticleStage::SOLVER_UPDATE, opIdx, candSlot, 3u, 2u, dynMask, dMin, dMax,
                                                      false);
                            if (dMin < 0.f) {
                                addDiag(emIdx, ParticleStage::SOLVER_UPDATE, opIdx, "SolveForcesOp linearDrag must be non-negative");
                                return;
                            }
                            GpuSolveForcesParams p{{dMin, cfg.angularDrag, cfg.maxSpeed, cfg.quadraticDrag}};
                            if (dynMask != 0u) {
                                gpuOp.dynamicSlot = candSlot;
                                gpuOp.flags |= (dynMask << GPU_OP_DYN_MASK_SHIFT);
                                ++program.dynamicFloat4Count;
                            }
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, SizeOverLifeOp> || std::is_same_v<T, RotationOverLifeOp>) {
                            std::string err;
                            if (!IsValidParticleEnum(cfg.mode) || !ValidateParticleCurve(cfg.curve, 1u, false, err)) {
                                addDiag(emIdx, ParticleStage::SOLVER_UPDATE, opIdx, err.empty() ? "OverLife curve op invalid" : err);
                                return;
                            }
                            const auto [row, ch] = baker.BakeScalarCurve(cfg.curve);
                            GpuLutModifierParams p{row, ch, static_cast<uint32_t>(cfg.mode), 1.f};
                            if constexpr (std::is_same_v<T, SizeOverLifeOp>) {
                                if (cfg.mode == ParticleModifierMode::MULTIPLY_INITIAL || cfg.mode == ParticleModifierMode::OVERRIDE)
                                    solverResetsSize = true;
                            }
                            gpuOp.flags |= PackOpMode(static_cast<uint32_t>(cfg.mode));
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, VelocityScaleOverLifeOp>) {
                            std::string err;
                            if (!ValidateParticleCurve(cfg.curve, 1u, false, err)) {
                                addDiag(emIdx, ParticleStage::SOLVER_UPDATE, opIdx, err.empty() ? "VelocityScaleOverLifeOp curve empty" : err);
                                return;
                            }
                            const auto [row, ch] = baker.BakeScalarCurve(cfg.curve);
                            GpuLutModifierParams p{row, ch, static_cast<uint32_t>(ParticleModifierMode::MULTIPLY_INITIAL), 1.f};
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, ColorOverLifeOp>) {
                            std::string err;
                            if (!IsValidParticleEnum(cfg.mode) || !ValidateParticleCurve(cfg.gradient, 4u, false, err)) {
                                addDiag(emIdx, ParticleStage::SOLVER_UPDATE, opIdx, err.empty() ? "ColorOverLifeOp gradient invalid" : err);
                                return;
                            }
                            const uint32_t       row = baker.BakeColorCurve(cfg.gradient);
                            GpuLutModifierParams p{row, 0xfu, static_cast<uint32_t>(cfg.mode), 1.f};
                            if (cfg.mode == ParticleModifierMode::MULTIPLY_INITIAL || cfg.mode == ParticleModifierMode::OVERRIDE)
                                solverResetsColor = true;
                            gpuOp.flags |= PackOpMode(static_cast<uint32_t>(cfg.mode));
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, ColorBySpeedOp>) {
                            std::string err;
                            if (!IsValidParticleEnum(cfg.mode) || !IsFinite(cfg.minSpeed) || !IsFinite(cfg.maxSpeed) || cfg.minSpeed < 0.f ||
                                cfg.maxSpeed <= cfg.minSpeed || !ValidateParticleCurve(cfg.gradient, 4u, false, err)) {
                                addDiag(emIdx, ParticleStage::SOLVER_UPDATE, opIdx, err.empty() ? "ColorBySpeedOp invalid" : err);
                                return;
                            }
                            const uint32_t        row = baker.BakeColorCurve(cfg.gradient);
                            GpuColorBySpeedParams p{row, static_cast<uint32_t>(cfg.mode), cfg.minSpeed, 1.f / (cfg.maxSpeed - cfg.minSpeed)};
                            if (cfg.mode == ParticleModifierMode::MULTIPLY_INITIAL || cfg.mode == ParticleModifierMode::OVERRIDE)
                                solverResetsColor = true;
                            gpuOp.flags |= PackOpMode(static_cast<uint32_t>(cfg.mode));
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, SubUvAnimationOp>) {
                            std::string err;
                            if (!IsValidParticleEnum(cfg.mode) || cfg.columns < 1u || cfg.columns > MAX_PARTICLE_SUB_UV_DIMENSION || cfg.rows < 1u ||
                                cfg.rows > MAX_PARTICLE_SUB_UV_DIMENSION || !IsFinite(cfg.fps) || cfg.fps < 0.f ||
                                !ValidateParticleCurve(cfg.frameCurve, 1u, cfg.mode != ParticleSubUvMode::CURVE, err)) {
                                addDiag(emIdx, ParticleStage::SOLVER_UPDATE, opIdx, err.empty() ? "SubUvAnimationOp invalid" : err);
                                return;
                            }
                            GpuSubUvParams p{{static_cast<float>(cfg.columns), static_cast<float>(cfg.rows), cfg.fps,
                                              static_cast<float>(static_cast<uint32_t>(cfg.mode))},
                                             0u,
                                             0u,
                                             0u,
                                             0u};
                            if (cfg.mode == ParticleSubUvMode::CURVE) {
                                const auto [row, ch] = baker.BakeScalarCurve(cfg.frameCurve);
                                p.lutRow             = row;
                                p.lutChannel         = ch;
                            }
                            program.subUvColumns = cfg.columns;
                            program.subUvRows    = cfg.rows;
                            gpuOp.flags |= PackOpMode(static_cast<uint32_t>(cfg.mode));
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, FlickerOverLifeOp>) {
                            if (!IsFinite(cfg.frequency) || cfg.frequency < 0.f || !IsFinite(cfg.amplitude) || cfg.amplitude < 0.f ||
                                cfg.amplitude > 1.f || !IsFinite(cfg.phaseJitter) || cfg.phaseJitter < 0.f) {
                                addDiag(emIdx, ParticleStage::SOLVER_UPDATE, opIdx, "FlickerOverLifeOp invalid values");
                                return;
                            }
                            GpuFlickerParams p{{cfg.frequency, cfg.amplitude, cfg.phaseJitter, 0.f}};
                            const uint32_t   flickerMode = (solverResetsColor ? 0u : 1u) | (solverResetsSize ? 0u : 2u);
                            gpuOp.flags |= (cfg.affectAlpha ? GPU_OP_FLAG_AFFECT_ALPHA : 0u) | (cfg.affectSize ? GPU_OP_FLAG_AFFECT_SIZE : 0u) |
                                           PackOpMode(flickerMode);
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, KillBoxConstraintOp>) {
                            if (!IsValidParticleEnum(cfg.space) || !IsFinite(cfg.min) || !IsFinite(cfg.max) || cfg.min.x > cfg.max.x ||
                                cfg.min.y > cfg.max.y || cfg.min.z > cfg.max.z) {
                                addDiag(emIdx, ParticleStage::SOLVER_UPDATE, opIdx, "KillBoxConstraintOp invalid bounds");
                                return;
                            }
                            GpuKillBoxParams p{{cfg.min.x, cfg.min.y, cfg.min.z, 0.f}, {cfg.max.x, cfg.max.y, cfg.max.z, 0.f}};
                            gpuOp.flags |= SpaceFlag(cfg.space) | (cfg.invert ? GPU_OP_FLAG_INVERT_VOLUME : 0u);
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, KillSphereConstraintOp>) {
                            if (!IsValidParticleEnum(cfg.space) || !IsFinite(cfg.center) || !IsFinite(cfg.radius) || cfg.radius < 0.f) {
                                addDiag(emIdx, ParticleStage::SOLVER_UPDATE, opIdx, "KillSphereConstraintOp invalid center or radius");
                                return;
                            }
                            GpuKillSphereParams p{{cfg.center.x, cfg.center.y, cfg.center.z, cfg.radius}};
                            gpuOp.flags |= SpaceFlag(cfg.space) | (cfg.invert ? GPU_OP_FLAG_INVERT_VOLUME : 0u);
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, PlanarCollisionConstraintOp>) {
                            if (!IsValidParticleEnum(cfg.space) || !IsFinite(cfg.planeNormal) || !IsFinite(cfg.planeDistance) ||
                                !IsFinite(cfg.bounce) || cfg.bounce < 0.f || cfg.bounce > 2.f || !IsFinite(cfg.friction) || cfg.friction < 0.f ||
                                cfg.friction > 1.f || !IsFinite(cfg.particleRadius) || cfg.particleRadius < 0.f) {
                                addDiag(emIdx, ParticleStage::SOLVER_UPDATE, opIdx, "PlanarCollisionConstraintOp invalid values");
                                return;
                            }
                            const Vector3            n = SafeNormalize(cfg.planeNormal, {0.f, 1.f, 0.f});
                            GpuPlanarCollisionParams p{{n.x, n.y, n.z, cfg.planeDistance}, {cfg.bounce, cfg.friction, cfg.particleRadius, 0.f}};
                            gpuOp.flags |= SpaceFlag(cfg.space) | (cfg.killOnCollide ? GPU_OP_FLAG_KILL_ON_COLLIDE : 0u);
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        } else if constexpr (std::is_same_v<T, SphereCollisionConstraintOp>) {
                            if (!IsValidParticleEnum(cfg.space) || !IsFinite(cfg.center) || !IsFinite(cfg.radius) || cfg.radius <= 0.f ||
                                !IsFinite(cfg.bounce) || cfg.bounce < 0.f || cfg.bounce > 2.f || !IsFinite(cfg.friction) || cfg.friction < 0.f ||
                                cfg.friction > 1.f || !IsFinite(cfg.particleRadius) || cfg.particleRadius < 0.f) {
                                addDiag(emIdx, ParticleStage::SOLVER_UPDATE, opIdx, "SphereCollisionConstraintOp invalid values");
                                return;
                            }
                            GpuSphereCollisionParams p{{cfg.center.x, cfg.center.y, cfg.center.z, cfg.radius},
                                                       {cfg.bounce, cfg.friction, cfg.particleRadius, 0.f}};
                            gpuOp.flags |= SpaceFlag(cfg.space) | (cfg.killOnCollide ? GPU_OP_FLAG_KILL_ON_COLLIDE : 0u) |
                                           (cfg.inside ? GPU_OP_FLAG_COLLIDE_INSIDE : 0u);
                            gpuOp.paramOffset = AppendGpuParamBlock(program.paramArena, p);
                            program.opStream.push_back(gpuOp);
                        }
                    },
                    node.payload);
            }
            program.solverOpCount = static_cast<uint32_t>(program.opStream.size()) - program.solverOpOffset;

            // ---- Stage 5: Renderers (pluggable, lowers to 16B paramBlock per renderer type) ----
            for (uint32_t rIdx = 0; rIdx < em.renderers.size(); ++rIdx) {
                const auto &node = em.renderers[rIdx];
                if (!node.enabled)
                    continue;
                std::visit(
                    [&](const auto &r) {
                        using T = std::decay_t<decltype(r)>;
                        if constexpr (std::is_same_v<T, SpriteRendererConfig>) {
                            if (!IsValidParticleEnum(r.alignment) || !IsValidParticleEnum(r.blend) || !IsFinite(r.pivotOffset) ||
                                !IsFinite(r.facingAxis) || !IsFinite(r.velocityStretch) || r.velocityStretch < 0.f || r.velocityStretch > 10.f ||
                                !IsFinite(r.stretchMinLength) || r.stretchMinLength < 0.f || !IsFinite(r.stretchMaxLength) || r.stretchMaxLength < 0.f ||
                                (r.stretchMaxLength > 0.f && r.stretchMinLength > r.stretchMaxLength) || !IsFinite(r.emissiveScale) ||
                                r.emissiveScale < 0.f || !IsFinite(r.softFadeDistance) || (r.softParticles && r.softFadeDistance <= 0.f)) {
                                addDiag(emIdx, ParticleStage::RENDER, rIdx, "SpriteRendererConfig is invalid");
                                return;
                            }
                            CompiledRenderer cr;
                            cr.name    = node.name;
                            cr.type    = ParticleRendererType::SPRITE;
                            cr.blend   = r.blend;
                            cr.texture = r.texture.GetId();
                            const Vector3         axis = SafeNormalize(r.facingAxis, {0.f, 1.f, 0.f});
                            GpuSpriteRenderParams gp;
                            gp.pivotStretch  = {r.pivotOffset.x, r.pivotOffset.y, r.velocityStretch,
                                                static_cast<float>(static_cast<uint32_t>(r.alignment))};
                            gp.stretchLimits = {r.stretchMinLength, r.stretchMaxLength, r.emissiveScale,
                                                r.softParticles ? (1.f / r.softFadeDistance) : 0.f};
                            gp.facingAxis    = {axis.x, axis.y, axis.z, 0.f};
                            AppendGpuParamBlock(cr.paramBlock, gp);
                            cr.variantKey = ComputeRendererVariantKey(cr);
                            program.renderers.push_back(std::move(cr));
                        } else if constexpr (std::is_same_v<T, RibbonRendererConfig>) {
                            if (!IsValidParticleEnum(r.blend) || !IsValidParticleEnum(r.uvMode) || !IsFinite(r.width) || r.width <= 0.f ||
                                r.tessellation == 0u || r.tessellation > 32u || !IsFinite(r.uvTileLength) || r.uvTileLength <= 0.f ||
                                !IsFinite(r.uvScrollSpeed) || !IsFinite(r.widthTaper) || r.widthTaper < 0.f || !IsFinite(r.alphaTaper) ||
                                r.alphaTaper < 0.f || !IsFinite(r.minSegmentDistance) || r.minSegmentDistance < 0.f || !IsFinite(r.emissiveScale) ||
                                r.emissiveScale < 0.f) {
                                addDiag(emIdx, ParticleStage::RENDER, rIdx, "RibbonRendererConfig parameters are invalid");
                                return;
                            }
                            CompiledRenderer cr;
                            cr.name    = node.name;
                            cr.type    = ParticleRendererType::RIBBON;
                            cr.blend   = r.blend;
                            cr.texture = r.texture.GetId();
                            GpuRibbonRenderParams gp;
                            gp.widthTessFace  = {r.width, static_cast<float>(r.tessellation), r.faceCamera ? 1.f : 0.f,
                                                 static_cast<float>(static_cast<uint32_t>(r.uvMode))};
                            gp.uvAndTaper     = {r.uvTileLength, r.uvScrollSpeed, r.widthTaper, r.alphaTaper};
                            gp.motionEmissive = {r.minSegmentDistance, r.emissiveScale, 0.f, 0.f};
                            AppendGpuParamBlock(cr.paramBlock, gp);
                            cr.variantKey = ComputeRendererVariantKey(cr);
                            program.renderers.push_back(std::move(cr));
                        } else if constexpr (std::is_same_v<T, MeshRendererConfig>) {
                            if (!IsValidParticleEnum(r.primitive) || !IsValidParticleEnum(r.blend) || !IsFinite(r.meshScale) || r.meshScale.x <= 0.f ||
                                r.meshScale.y <= 0.f || r.meshScale.z <= 0.f || !IsFinite(r.emissiveScale) || r.emissiveScale < 0.f) {
                                addDiag(emIdx, ParticleStage::RENDER, rIdx, "MeshRendererConfig parameters are invalid");
                                return;
                            }
                            CompiledRenderer cr;
                            cr.name    = node.name;
                            cr.type    = ParticleRendererType::MESH;
                            cr.blend   = r.blend;
                            cr.texture = r.texture.GetId();
                            cr.mesh    = r.mesh.GetId();
                            GpuMeshRenderParams gp;
                            gp.scaleEmissive = {r.meshScale.x, r.meshScale.y, r.meshScale.z, r.emissiveScale};
                            gp.flags         = {static_cast<float>(static_cast<uint32_t>(r.primitive)), r.velocityAlign ? 1.f : 0.f,
                                                r.doubleSided ? 1.f : 0.f, 0.f};
                            AppendGpuParamBlock(cr.paramBlock, gp);
                            cr.variantKey = ComputeRendererVariantKey(cr);
                            program.renderers.push_back(std::move(cr));
                        }
                    },
                    node.payload);
            }

            // ---- Decoupled Emitter WorldSignal Rules ----
            if (em.signals.size() > MAX_PARTICLE_SIGNAL_RULES) {
                addDiag(emIdx, ParticleStage::EMITTER_UPDATE, 0u, "Emitter exceeds maximum signal rules");
            } else {
                for (uint32_t sIdx = 0; sIdx < em.signals.size(); ++sIdx) {
                    const auto &rule = em.signals[sIdx];
                    if (rule.tag.GetStr().empty() || rule.tag.GetStr().size() > 256u || !IsValidParticleEnum(rule.trigger) ||
                        !IsValidParticleEnum(rule.aggregation) || !IsFinite(rule.minIntervalSeconds) || rule.minIntervalSeconds < 0.f ||
                        rule.maxSignalsPerFrame == 0u || rule.maxSignalsPerFrame > 64u || !IsFinite(rule.intensityScale) ||
                        rule.intensityScale < 0.f || rule.referenceCount == 0u || rule.payloadJson.size() > 4096u) {
                        addDiag(emIdx, ParticleStage::EMITTER_UPDATE, sIdx, "Emitter signal rule has invalid values");
                        continue;
                    }
                    CompiledSignalRule cr;
                    cr.tag                = rule.tag;
                    cr.trigger            = rule.trigger;
                    cr.aggregation        = rule.aggregation;
                    cr.minIntervalSeconds = rule.minIntervalSeconds;
                    cr.maxSignalsPerFrame = rule.maxSignalsPerFrame;
                    cr.intensityScale     = rule.intensityScale;
                    cr.referenceCount     = rule.referenceCount;
                    cr.payloadJson        = rule.payloadJson;
                    if (rule.trigger == ParticleSignalTrigger::ON_PARTICLE_BIRTH) {
                        program.eventTriggerMask |= (1u << static_cast<uint32_t>(ParticleEventTrigger::ON_BIRTH));
                    } else if (rule.trigger == ParticleSignalTrigger::ON_PARTICLE_DEATH) {
                        program.eventTriggerMask |= (1u << static_cast<uint32_t>(ParticleEventTrigger::ON_DEATH));
                    } else if (rule.trigger == ParticleSignalTrigger::ON_PARTICLE_COLLIDE) {
                        program.eventTriggerMask |= (1u << static_cast<uint32_t>(ParticleEventTrigger::ON_COLLIDE));
                    }
                    program.signals.push_back(std::move(cr));
                }
            }

            if (result.diagnostics.size() != diagCountBefore)
                continue;

            program.estimatedGpuBytes =
                static_cast<uint64_t>(program.capacity) * (sizeof(ParticleState) + sizeof(uint32_t) * 3u) + sizeof(GpuEmitterCounterBlock) +
                static_cast<uint64_t>(program.opStream.size()) * sizeof(GpuStageOp) +
                static_cast<uint64_t>(program.paramArena.size()) * sizeof(Vector4) +
                static_cast<uint64_t>(program.lutAtlas.texels.size()) * sizeof(Vector4);

            std::string valErr;
            if (!ValidateCompiledEmitter(program, valErr)) {
                addDiag(emIdx, ParticleStage::EMITTER_INIT, 0u, std::move(valErr));
                continue;
            }
            program.hash = HashCompiledEmitter(program);
            result.system.emitters.push_back(std::move(program));
        }

        // Resolve and DAG-validate sub-emitter links once all emitter names are known.
        if (result.diagnostics.empty() && result.system.emitters.size() == desc.emitters.size()) {
            std::unordered_map<std::string_view, uint32_t> nameToIndex;
            nameToIndex.reserve(desc.emitters.size());
            for (uint32_t i = 0; i < desc.emitters.size(); ++i)
                nameToIndex.emplace(desc.emitters[i].name.GetStr(), i);

            for (uint32_t emIdx = 0; emIdx < desc.emitters.size(); ++emIdx) {
                const auto &rules = desc.emitters[emIdx].subEmitters;
                if (rules.size() > MAX_PARTICLE_SUB_EMITTERS) {
                    addDiag(emIdx, ParticleStage::EMITTER_UPDATE, 0u, "Emitter exceeds maximum sub-emitter count");
                    continue;
                }
                auto &prog = result.system.emitters[emIdx];
                for (uint32_t rIdx = 0; rIdx < rules.size(); ++rIdx) {
                    const auto &rule = rules[rIdx];
                    const auto  it   = nameToIndex.find(rule.targetEmitter.GetStr());
                    if (it == nameToIndex.end()) {
                        addDiag(emIdx, ParticleStage::EMITTER_UPDATE, rIdx,
                                "Sub-emitter target not found: " + std::string(rule.targetEmitter.GetStr()));
                        continue;
                    }
                    if (it->second == emIdx) {
                        addDiag(emIdx, ParticleStage::EMITTER_UPDATE, rIdx, "Sub-emitter cannot target itself");
                        continue;
                    }
                    if (!IsValidParticleEnum(rule.trigger) || rule.spawnCount == 0u || rule.spawnCount > MAX_PARTICLE_CAPACITY ||
                        !IsFinite(rule.probability) || rule.probability < 0.f || rule.probability > 1.f || !IsFinite(rule.inheritVelocity) ||
                        !IsFinite(rule.inheritSizeScale) || rule.inheritSizeScale < 0.f) {
                        addDiag(emIdx, ParticleStage::EMITTER_UPDATE, rIdx, "Sub-emitter rule has invalid values");
                        continue;
                    }
                    CompiledSubEmitterRule cr;
                    cr.targetEmitterIndex = it->second;
                    cr.trigger            = rule.trigger;
                    cr.spawnCount         = rule.spawnCount;
                    cr.probability        = rule.probability;
                    cr.inheritVelocity    = rule.inheritVelocity;
                    cr.inheritColor       = rule.inheritColor;
                    cr.inheritSizeScale   = rule.inheritSizeScale;
                    prog.eventTriggerMask |= (1u << static_cast<uint32_t>(rule.trigger));
                    prog.subEmitters.push_back(cr);
                }
                if (!prog.subEmitters.empty()) {
                    prog.estimatedGpuBytes += static_cast<uint64_t>(MAX_PARTICLE_EVENTS_PER_FRAME) * sizeof(GpuParticleEvent);
                    prog.hash = HashCompiledEmitter(prog);
                }
            }

            if (result.diagnostics.empty()) {
                std::string sysErr;
                if (!ValidateCompiledSystem(result.system, sysErr))
                    addDiag(0u, ParticleStage::EMITTER_INIT, 0u, std::move(sysErr));
            }
        }

        result.succeeded = result.diagnostics.empty() && !result.system.emitters.empty();
        if (result.succeeded) {
            result.system.hash = HashCompiledSystem(result.system);
        } else {
            result.system = {};
        }
        return result;
    }

} // namespace sky::particle
