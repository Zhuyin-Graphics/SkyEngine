#include <particle/ParticleCompiled.h>

#include <core/hash/Fnv1a.h>
#include <core/math/MathUtil.h>
#include <particle/ParticleOps.h>
#include <particle/ParticleState.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <span>
#include <string_view>
#include <vector>

namespace sky::particle {
    namespace {
        uint64_t HashBytes(uint64_t hash, const void *data, size_t size) noexcept
        {
            return Fnv1a64(std::span<const uint8_t>(static_cast<const uint8_t *>(data), size), hash);
        }
    } // namespace

    Vector4 ParticleLutAtlas::Sample(uint32_t row, float t) const noexcept
    {
        if (width == 0u || row >= rowCount || texels.size() < static_cast<size_t>(rowCount) * width)
            return Vector4{1.f, 1.f, 1.f, 1.f};
        const float    clamped = std::isfinite(t) ? std::clamp(t, 0.f, 1.f) : 0.f;
        const float    u       = clamped * static_cast<float>(width - 1u);
        const uint32_t idx0    = std::min(static_cast<uint32_t>(u), width - 1u);
        const uint32_t idx1    = std::min(idx0 + 1u, width - 1u);
        const float    frac    = u - static_cast<float>(idx0);
        const size_t   base    = static_cast<size_t>(row) * width;
        const Vector4 &a       = texels[base + idx0];
        const Vector4 &b       = texels[base + idx1];
        return a + (b - a) * frac;
    }

    float ParticleLutAtlas::SampleChannel(uint32_t row, uint32_t channel, float t) const noexcept
    {
        const Vector4 v = Sample(row, t);
        return channel < 4u ? v.v[channel] : v.x;
    }

    uint64_t HashCompiledEmitter(const CompiledEmitterProgram &program) noexcept
    {
        uint64_t   hash = FNVOffsetBias64;
        const auto u64  = [&](uint64_t value) {
            for (uint32_t b = 0; b < 8; ++b) {
                const uint8_t byte = static_cast<uint8_t>(value >> (b * 8u));
                hash               = HashBytes(hash, &byte, 1u);
            }
        };
        const auto f32 = [&](float value) {
            const uint32_t bits = std::bit_cast<uint32_t>(value);
            u64(bits == 0x80000000u ? 0u : bits);
        };
        const auto vec3 = [&](const Vector3 &v) {
            f32(v.x);
            f32(v.y);
            f32(v.z);
        };
        const auto vec4 = [&](const Vector4 &v) {
            f32(v.x);
            f32(v.y);
            f32(v.z);
            f32(v.w);
        };
        const auto str = [&](std::string_view s) {
            u64(s.size());
            hash = HashBytes(hash, s.data(), s.size());
        };

        str(program.name.GetStr());
        u64(program.enabled ? 1u : 0u);
        u64(static_cast<uint32_t>(program.simTarget));
        u64(static_cast<uint32_t>(program.simSpace));
        u64(program.capacity);
        u64(program.spawnOpOffset);
        u64(program.spawnOpCount);
        u64(program.solverOpOffset);
        u64(program.solverOpCount);
        u64(program.subUvColumns);
        u64(program.subUvRows);
        u64(program.eventTriggerMask);
        u64(program.dynamicFloat4Count);

        const auto &c = program.control;
        f32(c.duration);
        f32(c.startDelay);
        u64(static_cast<uint32_t>(c.loopMode));
        u64(c.loopCount);
        u64(static_cast<uint32_t>(c.completionMode));
        f32(c.warmupSeconds);
        u64(static_cast<uint32_t>(c.seedMode));
        u64(c.fixedSeed);
        vec3(c.localBounds.min);
        vec3(c.localBounds.max);
        f32(c.spawnRateConstant);
        u64(c.spawnRateLutRow);
        u64(c.spawnRateLutChannel);
        u64(c.spawnRateUserParamIndex);
        f32(c.spawnRateScale);
        f32(c.spawnRateBias);
        f32(c.rateScaleConstant);
        u64(c.rateScaleUserParamIndex);
        f32(c.rateScaleScale);
        f32(c.rateScaleBias);
        f32(c.spawnPerUnitRate);
        f32(c.spawnPerUnitMinSpeed);
        u64(c.spawnPerUnitUserParamIndex);
        f32(c.spawnPerUnitScale);
        f32(c.spawnPerUnitBias);
        u64(c.bursts.size());
        for (const auto &b : c.bursts) {
            f32(b.time);
            u64(b.countMin);
            u64(b.countMax);
            u64(b.cycles);
            f32(b.interval);
            f32(b.probability);
        }

        u64(program.opStream.size());
        for (const auto &op : program.opStream) {
            u64(op.opCode);
            u64(op.flags);
            u64(op.paramOffset);
            u64(op.dynamicSlot);
        }
        u64(program.paramArena.size());
        for (const auto &slot : program.paramArena)
            vec4(slot);
        u64(program.dynamicBindings.size());
        for (const auto &b : program.dynamicBindings) {
            u64(b.userParamIndex);
            u64(b.dynamicFloat4Index);
            u64(b.channel);
            u64(static_cast<uint32_t>(b.kind));
            f32(b.scale);
            vec3(b.bias);
            u64(b.lutRow);
            u64(b.lutChannel);
        }
        u64(program.lutAtlas.width);
        u64(program.lutAtlas.rowCount);
        for (const auto &t : program.lutAtlas.texels)
            vec4(t);
        u64(program.renderers.size());
        for (const auto &r : program.renderers) {
            str(r.name.GetStr());
            u64(static_cast<uint32_t>(r.type));
            u64(static_cast<uint32_t>(r.blend));
            hash = HashBytes(hash, r.texture.data, sizeof(r.texture.data));
            hash = HashBytes(hash, r.mesh.data, sizeof(r.mesh.data));
            u64(r.variantKey);
            u64(r.paramBlock.size());
            for (const auto &slot : r.paramBlock)
                vec4(slot);
        }
        u64(program.subEmitters.size());
        for (const auto &s : program.subEmitters) {
            u64(s.targetEmitterIndex);
            u64(static_cast<uint32_t>(s.trigger));
            u64(s.spawnCount);
            f32(s.probability);
            f32(s.inheritVelocity);
            u64(s.inheritColor ? 1u : 0u);
            f32(s.inheritSizeScale);
        }
        u64(program.signals.size());
        for (const auto &sig : program.signals) {
            str(sig.tag.GetStr());
            u64(static_cast<uint32_t>(sig.trigger));
            u64(static_cast<uint32_t>(sig.aggregation));
            f32(sig.minIntervalSeconds);
            u64(sig.maxSignalsPerFrame);
            f32(sig.intensityScale);
            u64(sig.referenceCount);
            str(sig.payloadJson);
        }
        return hash;
    }

    uint64_t HashCompiledSystem(const CompiledParticleSystem &system) noexcept
    {
        uint64_t   hash = FNVOffsetBias64;
        const auto u64  = [&](uint64_t value) {
            for (uint32_t b = 0; b < 8; ++b) {
                const uint8_t byte = static_cast<uint8_t>(value >> (b * 8u));
                hash               = HashBytes(hash, &byte, 1u);
            }
        };
        const auto f32 = [&](float value) {
            const uint32_t bits = std::bit_cast<uint32_t>(value);
            u64(bits == 0x80000000u ? 0u : bits);
        };
        u64(system.schemaVersion);
        f32(system.settings.fixedBounds.min.x);
        f32(system.settings.fixedBounds.min.y);
        f32(system.settings.fixedBounds.min.z);
        f32(system.settings.fixedBounds.max.x);
        f32(system.settings.fixedBounds.max.y);
        f32(system.settings.fixedBounds.max.z);
        f32(system.settings.lod.startDistance);
        f32(system.settings.lod.endDistance);
        f32(system.settings.lod.minRateScale);
        f32(system.settings.lod.cullDistance);
        u64(system.userParameters.size());
        for (const auto &p : system.userParameters) {
            const auto name = p.name.GetStr();
            u64(name.size());
            hash = HashBytes(hash, name.data(), name.size());
            u64(static_cast<uint32_t>(p.type));
            f32(p.floatDefault);
            f32(p.vec3Default.x);
            f32(p.vec3Default.y);
            f32(p.vec3Default.z);
            f32(p.colorDefault.r);
            f32(p.colorDefault.g);
            f32(p.colorDefault.b);
            f32(p.colorDefault.a);
            u64(p.boolDefault ? 1u : 0u);
        }
        u64(system.emitters.size());
        for (const auto &e : system.emitters)
            u64(e.hash);
        return hash;
    }

    bool ValidateCompiledEmitter(const CompiledEmitterProgram &program, std::string &error)
    {
        if (program.name.GetStr().empty() || program.name.GetStr().size() > 256u)
            return error = "Compiled emitter requires a bounded non-empty name", false;
        if (!IsValidParticleEnum(program.simTarget) || !IsValidParticleEnum(program.simSpace))
            return error = "Compiled emitter simTarget or simSpace is invalid", false;
        if (program.capacity == 0u || program.capacity > MAX_PARTICLE_CAPACITY)
            return error = "Compiled emitter capacity is out of range", false;
        if (program.opStream.size() > MAX_PARTICLE_OPS_PER_EMITTER || program.renderers.size() > MAX_PARTICLE_RENDERERS)
            return error = "Compiled emitter exceeds op or renderer limits", false;
        if (program.spawnOpOffset > program.opStream.size() || program.spawnOpCount > program.opStream.size() - program.spawnOpOffset ||
            program.solverOpOffset > program.opStream.size() || program.solverOpCount > program.opStream.size() - program.solverOpOffset)
            return error = "Compiled emitter stage op slices exceed opStream bounds", false;
        if (program.lutAtlas.width != PARTICLE_LUT_WIDTH ||
            program.lutAtlas.texels.size() != static_cast<size_t>(program.lutAtlas.rowCount) * program.lutAtlas.width)
            return error = "Compiled emitter LUT atlas dimensions are invalid", false;
        if (program.subUvColumns < 1u || program.subUvColumns > MAX_PARTICLE_SUB_UV_DIMENSION || program.subUvRows < 1u ||
            program.subUvRows > MAX_PARTICLE_SUB_UV_DIMENSION)
            return error = "Compiled emitter SubUV grid is invalid", false;
        const auto &c = program.control;
        if (!IsFinite(c.duration) || c.duration <= 0.f || !IsFinite(c.startDelay) || c.startDelay < 0.f ||
            !IsValidParticleEnum(c.loopMode) || (c.loopMode == ParticleLoopMode::COUNT && c.loopCount == 0u) ||
            !IsValidParticleEnum(c.completionMode) || !IsFinite(c.warmupSeconds) || c.warmupSeconds < 0.f ||
            c.warmupSeconds > MAX_PARTICLE_WARMUP_SECONDS || !IsValidParticleEnum(c.seedMode) || !c.localBounds.Valid() ||
            !IsFinite(c.spawnRateConstant) || c.spawnRateConstant < 0.f || !IsFinite(c.spawnRateScale) || !IsFinite(c.spawnRateBias) ||
            !IsFinite(c.rateScaleConstant) || c.rateScaleConstant < 0.f || !IsFinite(c.rateScaleScale) || !IsFinite(c.rateScaleBias) ||
            !IsFinite(c.spawnPerUnitRate) || c.spawnPerUnitRate < 0.f || !IsFinite(c.spawnPerUnitMinSpeed) || c.spawnPerUnitMinSpeed < 0.f ||
            !IsFinite(c.spawnPerUnitScale) || !IsFinite(c.spawnPerUnitBias))
            return error = "Compiled emitter control parameters are invalid", false;
        for (const auto &b : c.bursts) {
            if (!IsFinite(b.time) || b.time < 0.f || b.countMin > b.countMax || b.countMax > MAX_PARTICLE_CAPACITY ||
                !IsFinite(b.interval) || b.interval < 0.f || (b.interval > 0.f && b.interval < 1e-4f) || !IsFinite(b.probability) ||
                b.probability < 0.f || b.probability > 1.f)
                return error = "Compiled emitter burst schedule is invalid", false;
        }
        if (c.spawnRateLutRow != INVALID_PARTICLE_SLOT && c.spawnRateLutRow >= program.lutAtlas.rowCount)
            return error = "Compiled spawnRate LUT row is out of bounds", false;
        for (const auto &v : program.paramArena)
            if (!IsFinite(v))
                return error = "Compiled paramArena contains non-finite value", false;
        for (const auto &t : program.lutAtlas.texels)
            if (!IsFinite(t))
                return error = "Compiled LUT atlas contains non-finite value", false;
        for (const auto &op : program.opStream) {
            const auto code = static_cast<ParticleOpCode>(op.opCode);
            if (!IsValidParticleEnum(code) || op.paramOffset > program.paramArena.size())
                return error = "Compiled opStream entry is invalid", false;
            if (op.dynamicSlot != INVALID_PARTICLE_SLOT && op.dynamicSlot >= program.dynamicFloat4Count)
                return error = "Compiled op dynamicSlot exceeds dynamicFloat4Count", false;
            if (code == ParticleOpCode::INIT_ATTRIBUTES && (((op.flags >> GPU_OP_DYN_MASK_SHIFT) & 8u) != 0u)) {
                if (op.dynamicSlot == INVALID_PARTICLE_SLOT || op.dynamicSlot + 1u >= program.dynamicFloat4Count)
                    return error = "Compiled INIT_ATTRIBUTES dynamic color slot is out of bounds", false;
            }
        }
        for (const auto &b : program.dynamicBindings) {
            if (!IsValidParticleEnum(b.kind) || b.dynamicFloat4Index >= program.dynamicFloat4Count || b.channel >= 4u || !IsFinite(b.scale) ||
                !IsFinite(b.bias))
                return error = "Compiled dynamic binding is out of bounds", false;
            if (b.kind == DynamicBindingKind::CURVE_SCALAR &&
                (b.lutRow >= program.lutAtlas.rowCount || b.lutChannel >= 4u))
                return error = "Compiled curve dynamic binding LUT index is out of bounds", false;
        }
        if (program.subEmitters.size() > MAX_PARTICLE_SUB_EMITTERS)
            return error = "Compiled emitter exceeds maximum sub-emitter rules", false;
        for (const auto &s : program.subEmitters) {
            if (!IsValidParticleEnum(s.trigger) || s.spawnCount == 0u || s.spawnCount > MAX_PARTICLE_CAPACITY || !IsFinite(s.probability) ||
                s.probability < 0.f || s.probability > 1.f || !IsFinite(s.inheritVelocity) || !IsFinite(s.inheritSizeScale) ||
                s.inheritSizeScale < 0.f)
                return error = "Compiled sub-emitter rule is invalid", false;
        }
        if (program.signals.size() > MAX_PARTICLE_SIGNAL_RULES)
            return error = "Compiled emitter exceeds maximum signal rules", false;
        for (const auto &sig : program.signals) {
            if (sig.tag.GetStr().empty() || sig.tag.GetStr().size() > 256u || !IsValidParticleEnum(sig.trigger) ||
                !IsValidParticleEnum(sig.aggregation) || !IsFinite(sig.minIntervalSeconds) || sig.minIntervalSeconds < 0.f ||
                sig.maxSignalsPerFrame == 0u || sig.maxSignalsPerFrame > 64u || !IsFinite(sig.intensityScale) || sig.intensityScale < 0.f ||
                sig.referenceCount == 0u || sig.payloadJson.size() > 4096u)
                return error = "Compiled emitter signal rule is invalid", false;
        }
        for (const auto &r : program.renderers) {
            if (!IsValidParticleEnum(r.type) || !IsValidParticleEnum(r.blend))
                return error = "Compiled renderer enum is invalid", false;
            for (const auto &slot : r.paramBlock)
                if (!IsFinite(slot))
                    return error = "Compiled renderer paramBlock contains non-finite value", false;
        }
        return true;
    }

    bool ValidateCompiledSystem(const CompiledParticleSystem &system, std::string &error)
    {
        if (system.schemaVersion != 1u || system.emitters.empty() || system.emitters.size() > MAX_PARTICLE_EMITTERS ||
            !system.settings.fixedBounds.Valid() || !ValidateLodPolicy(system.settings.lod, error) ||
            system.userParameters.size() > MAX_PARTICLE_USER_PARAMETERS)
            return error.empty() ? (error = "Compiled particle system header is invalid", false) : false;
        const size_t n = system.emitters.size();
        for (const auto &e : system.emitters) {
            if (!ValidateCompiledEmitter(e, error))
                return false;
            for (const auto &s : e.subEmitters) {
                if (s.targetEmitterIndex >= n)
                    return error = "Compiled sub-emitter target index is out of range", false;
            }
        }
        // Acyclic DAG check for sub-emitter links.
        std::vector<uint8_t> color(n, 0u);
        const auto           hasCycle = [&](auto &self, size_t u) -> bool {
            color[u] = 1u;
            for (const auto &s : system.emitters[u].subEmitters) {
                const size_t v = s.targetEmitterIndex;
                if (color[v] == 1u)
                    return true;
                if (color[v] == 0u && self(self, v))
                    return true;
            }
            color[u] = 2u;
            return false;
        };
        for (size_t i = 0; i < n; ++i) {
            if (color[i] == 0u && hasCycle(hasCycle, i))
                return error = "Compiled sub-emitter graph contains a cycle", false;
        }
        return true;
    }

} // namespace sky::particle
