#include <particle/assets/ParticleEffectAsset.h>

#include <framework/asset/AssetManager.h>
#include <particle/assets/ParticleReflection.h>

namespace sky::particle {
    namespace {
        constexpr uint32_t MAGIC   = 0x50454350u; // 'PECP'
        constexpr uint32_t VERSION = 8u;

        void SaveVec4(BinaryOutputArchive &ar, const Vector4 &v)
        {
            ar.SaveValue(v.x);
            ar.SaveValue(v.y);
            ar.SaveValue(v.z);
            ar.SaveValue(v.w);
        }

        void LoadVec4(BinaryInputArchive &ar, Vector4 &v)
        {
            ar.LoadValue(v.x);
            ar.LoadValue(v.y);
            ar.LoadValue(v.z);
            ar.LoadValue(v.w);
        }

        void SaveEmitter(BinaryOutputArchive &ar, const CompiledEmitterProgram &e)
        {
            ar.SaveValue(e.hash);
            ar.SaveValue(e.name.GetStr());
            ar.SaveValue(e.enabled);
            ar.SaveValue(static_cast<uint32_t>(e.simTarget));
            ar.SaveValue(static_cast<uint32_t>(e.simSpace));
            ar.SaveValue(e.capacity);
            ar.SaveValue(e.spawnOpOffset);
            ar.SaveValue(e.spawnOpCount);
            ar.SaveValue(e.solverOpOffset);
            ar.SaveValue(e.solverOpCount);
            ar.SaveValue(e.subUvColumns);
            ar.SaveValue(e.subUvRows);
            ar.SaveValue(e.dynamicFloat4Count);
            ar.SaveValue(e.estimatedGpuBytes);
            ar.SaveValue(e.eventTriggerMask);

            const auto &c = e.control;
            ar.SaveValue(c.duration);
            ar.SaveValue(c.startDelay);
            ar.SaveValue(static_cast<uint32_t>(c.loopMode));
            ar.SaveValue(c.loopCount);
            ar.SaveValue(static_cast<uint32_t>(c.completionMode));
            ar.SaveValue(c.warmupSeconds);
            ar.SaveValue(static_cast<uint32_t>(c.seedMode));
            ar.SaveValue(c.fixedSeed);
            SaveVec3(ar, c.localBounds.min);
            SaveVec3(ar, c.localBounds.max);
            ar.SaveValue(c.spawnRateConstant);
            ar.SaveValue(c.spawnRateLutRow);
            ar.SaveValue(c.spawnRateLutChannel);
            ar.SaveValue(c.spawnRateUserParamIndex);
            ar.SaveValue(c.spawnRateScale);
            ar.SaveValue(c.spawnRateBias);
            ar.SaveValue(c.rateScaleConstant);
            ar.SaveValue(c.rateScaleUserParamIndex);
            ar.SaveValue(c.rateScaleScale);
            ar.SaveValue(c.rateScaleBias);
            ar.SaveValue(c.spawnPerUnitRate);
            ar.SaveValue(c.spawnPerUnitMinSpeed);
            ar.SaveValue(c.spawnPerUnitUserParamIndex);
            ar.SaveValue(c.spawnPerUnitScale);
            ar.SaveValue(c.spawnPerUnitBias);
            ar.SaveValue(static_cast<uint32_t>(c.bursts.size()));
            for (const auto &b : c.bursts) {
                ar.SaveValue(b.time);
                ar.SaveValue(b.countMin);
                ar.SaveValue(b.countMax);
                ar.SaveValue(b.cycles);
                ar.SaveValue(b.interval);
                ar.SaveValue(b.probability);
            }

            ar.SaveValue(static_cast<uint32_t>(e.opStream.size()));
            for (const auto &op : e.opStream) {
                ar.SaveValue(op.opCode);
                ar.SaveValue(op.flags);
                ar.SaveValue(op.paramOffset);
                ar.SaveValue(op.dynamicSlot);
            }
            ar.SaveValue(static_cast<uint32_t>(e.paramArena.size()));
            for (const auto &slot : e.paramArena)
                SaveVec4(ar, slot);
            ar.SaveValue(static_cast<uint32_t>(e.dynamicBindings.size()));
            for (const auto &b : e.dynamicBindings) {
                ar.SaveValue(b.userParamIndex);
                ar.SaveValue(b.dynamicFloat4Index);
                ar.SaveValue(b.channel);
                ar.SaveValue(static_cast<uint32_t>(b.kind));
                ar.SaveValue(b.scale);
                SaveVec3(ar, b.bias);
                ar.SaveValue(b.lutRow);
                ar.SaveValue(b.lutChannel);
            }
            ar.SaveValue(e.lutAtlas.width);
            ar.SaveValue(e.lutAtlas.rowCount);
            for (const auto &t : e.lutAtlas.texels)
                SaveVec4(ar, t);

            ar.SaveValue(static_cast<uint32_t>(e.renderers.size()));
            for (const auto &r : e.renderers) {
                ar.SaveValue(r.name.GetStr());
                ar.SaveValue(static_cast<uint32_t>(r.type));
                ar.SaveValue(static_cast<uint32_t>(r.blend));
                ar.SaveValue(r.texture);
                ar.SaveValue(r.mesh);
                ar.SaveValue(r.variantKey);
                ar.SaveValue(static_cast<uint32_t>(r.paramBlock.size()));
                for (const auto &slot : r.paramBlock)
                    SaveVec4(ar, slot);
            }

            ar.SaveValue(static_cast<uint32_t>(e.subEmitters.size()));
            for (const auto &sub : e.subEmitters) {
                ar.SaveValue(static_cast<uint32_t>(sub.trigger));
                ar.SaveValue(sub.targetEmitterIndex);
                ar.SaveValue(sub.spawnCount);
                ar.SaveValue(sub.probability);
                ar.SaveValue(sub.inheritVelocity);
                ar.SaveValue(sub.inheritColor);
                ar.SaveValue(sub.inheritSizeScale);
            }

            ar.SaveValue(static_cast<uint32_t>(e.signals.size()));
            for (const auto &sig : e.signals) {
                ar.SaveValue(sig.tag.GetStr());
                ar.SaveValue(static_cast<uint32_t>(sig.trigger));
                ar.SaveValue(static_cast<uint32_t>(sig.aggregation));
                ar.SaveValue(sig.minIntervalSeconds);
                ar.SaveValue(sig.maxSignalsPerFrame);
                ar.SaveValue(sig.intensityScale);
                ar.SaveValue(sig.referenceCount);
                ar.SaveValue(sig.payloadJson);
            }
        }

        bool LoadEmitter(BinaryInputArchive &ar, CompiledEmitterProgram &e)
        {
            ar.LoadValue(e.hash);
            std::string name;
            if (!ar.LoadStringBounded(name, 256u) || name.empty() || name.find('\0') != std::string::npos)
                return false;
            e.name = Name(name.c_str());
            ar.LoadValue(e.enabled);
            uint32_t simTarget = 0u, simSpace = 0u;
            ar.LoadValue(simTarget);
            ar.LoadValue(simSpace);
            if (!ar.IsValid() || simTarget >= static_cast<uint32_t>(ParticleSimTarget::END) ||
                simSpace >= static_cast<uint32_t>(ParticleSimSpace::END))
                return false;
            e.simTarget = static_cast<ParticleSimTarget>(simTarget);
            e.simSpace  = static_cast<ParticleSimSpace>(simSpace);
            ar.LoadValue(e.capacity);
            ar.LoadValue(e.spawnOpOffset);
            ar.LoadValue(e.spawnOpCount);
            ar.LoadValue(e.solverOpOffset);
            ar.LoadValue(e.solverOpCount);
            ar.LoadValue(e.subUvColumns);
            ar.LoadValue(e.subUvRows);
            ar.LoadValue(e.dynamicFloat4Count);
            ar.LoadValue(e.estimatedGpuBytes);
            ar.LoadValue(e.eventTriggerMask);

            auto    &c          = e.control;
            uint32_t loopMode   = 0u;
            uint32_t compMode   = 0u;
            uint32_t seedMode   = 0u;
            uint32_t burstCount = 0u;
            ar.LoadValue(c.duration);
            ar.LoadValue(c.startDelay);
            ar.LoadValue(loopMode);
            ar.LoadValue(c.loopCount);
            ar.LoadValue(compMode);
            ar.LoadValue(c.warmupSeconds);
            ar.LoadValue(seedMode);
            ar.LoadValue(c.fixedSeed);
            LoadVec3(ar, c.localBounds.min);
            LoadVec3(ar, c.localBounds.max);
            ar.LoadValue(c.spawnRateConstant);
            ar.LoadValue(c.spawnRateLutRow);
            ar.LoadValue(c.spawnRateLutChannel);
            ar.LoadValue(c.spawnRateUserParamIndex);
            ar.LoadValue(c.spawnRateScale);
            ar.LoadValue(c.spawnRateBias);
            ar.LoadValue(c.rateScaleConstant);
            ar.LoadValue(c.rateScaleUserParamIndex);
            ar.LoadValue(c.rateScaleScale);
            ar.LoadValue(c.rateScaleBias);
            ar.LoadValue(c.spawnPerUnitRate);
            ar.LoadValue(c.spawnPerUnitMinSpeed);
            ar.LoadValue(c.spawnPerUnitUserParamIndex);
            ar.LoadValue(c.spawnPerUnitScale);
            ar.LoadValue(c.spawnPerUnitBias);
            if (!ar.IsValid() || loopMode >= static_cast<uint32_t>(ParticleLoopMode::END) ||
                compMode >= static_cast<uint32_t>(ParticleCompletionMode::END) || seedMode >= static_cast<uint32_t>(ParticleSeedMode::END) ||
                !ar.LoadCheckedCount(burstCount, MAX_PARTICLE_OPS_PER_STAGE, sizeof(float) * 3u + sizeof(uint32_t) * 3u))
                return false;
            c.loopMode       = static_cast<ParticleLoopMode>(loopMode);
            c.completionMode = static_cast<ParticleCompletionMode>(compMode);
            c.seedMode       = static_cast<ParticleSeedMode>(seedMode);
            c.bursts.resize(burstCount);
            for (auto &b : c.bursts) {
                ar.LoadValue(b.time);
                ar.LoadValue(b.countMin);
                ar.LoadValue(b.countMax);
                ar.LoadValue(b.cycles);
                ar.LoadValue(b.interval);
                ar.LoadValue(b.probability);
            }

            constexpr uint64_t minOpBytes =
                sizeof(GpuStageOp{}.opCode) + sizeof(GpuStageOp{}.flags) + sizeof(GpuStageOp{}.paramOffset) + sizeof(GpuStageOp{}.dynamicSlot);
            uint32_t opCount = 0u, arenaCount = 0u, bindCount = 0u;
            if (!ar.LoadCheckedCount(opCount, MAX_PARTICLE_OPS_PER_EMITTER, minOpBytes))
                return false;
            e.opStream.resize(opCount);
            for (auto &op : e.opStream) {
                ar.LoadValue(op.opCode);
                ar.LoadValue(op.flags);
                ar.LoadValue(op.paramOffset);
                ar.LoadValue(op.dynamicSlot);
            }
            if (!ar.LoadCheckedCount(arenaCount, 65536u, sizeof(float) * 4u))
                return false;
            e.paramArena.resize(arenaCount);
            for (auto &slot : e.paramArena)
                LoadVec4(ar, slot);

            if (!ar.LoadCheckedCount(bindCount, 1024u, sizeof(uint32_t) * 6u + sizeof(float) * 4u))
                return false;
            e.dynamicBindings.resize(bindCount);
            for (auto &b : e.dynamicBindings) {
                uint32_t kind = 0u;
                ar.LoadValue(b.userParamIndex);
                ar.LoadValue(b.dynamicFloat4Index);
                ar.LoadValue(b.channel);
                ar.LoadValue(kind);
                ar.LoadValue(b.scale);
                LoadVec3(ar, b.bias);
                ar.LoadValue(b.lutRow);
                ar.LoadValue(b.lutChannel);
                if (!ar.IsValid() || kind >= static_cast<uint32_t>(DynamicBindingKind::END))
                    return false;
                b.kind = static_cast<DynamicBindingKind>(kind);
            }

            ar.LoadValue(e.lutAtlas.width);
            if (!ar.IsValid() || e.lutAtlas.width != PARTICLE_LUT_WIDTH ||
                !ar.LoadCheckedCount(e.lutAtlas.rowCount, 512u, static_cast<uint64_t>(PARTICLE_LUT_WIDTH) * sizeof(float) * 4u))
                return false;
            e.lutAtlas.texels.resize(static_cast<size_t>(e.lutAtlas.rowCount) * e.lutAtlas.width);
            for (auto &t : e.lutAtlas.texels)
                LoadVec4(ar, t);

            uint32_t rendererCount = 0u;
            if (!ar.LoadCheckedCount(rendererCount, MAX_PARTICLE_RENDERERS, sizeof(uint32_t) * 5u + sizeof(Uuid) * 2u))
                return false;
            e.renderers.resize(rendererCount);
            for (auto &r : e.renderers) {
                std::string rName;
                uint32_t    rType = 0u, rBlend = 0u, pCount = 0u;
                if (!ar.LoadStringBounded(rName, 256u) || rName.find('\0') != std::string::npos)
                    return false;
                ar.LoadValue(rType);
                ar.LoadValue(rBlend);
                ar.LoadValue(r.texture);
                ar.LoadValue(r.mesh);
                ar.LoadValue(r.variantKey);
                if (!ar.IsValid() || rType >= static_cast<uint32_t>(ParticleRendererType::END) ||
                    rBlend >= static_cast<uint32_t>(ParticleBlendMode::END) || !ar.LoadCheckedCount(pCount, 64u, sizeof(float) * 4u))
                    return false;
                r.name  = Name(rName.c_str());
                r.type  = static_cast<ParticleRendererType>(rType);
                r.blend = static_cast<ParticleBlendMode>(rBlend);
                r.paramBlock.resize(pCount);
                for (auto &slot : r.paramBlock)
                    LoadVec4(ar, slot);
            }

            uint32_t subCount = 0u;
            if (!ar.LoadCheckedCount(subCount, MAX_PARTICLE_SUB_EMITTERS, sizeof(uint32_t) * 3u + sizeof(float) * 3u + sizeof(bool)))
                return false;
            e.subEmitters.resize(subCount);
            for (auto &sub : e.subEmitters) {
                uint32_t trig = 0u;
                ar.LoadValue(trig);
                ar.LoadValue(sub.targetEmitterIndex);
                ar.LoadValue(sub.spawnCount);
                ar.LoadValue(sub.probability);
                ar.LoadValue(sub.inheritVelocity);
                ar.LoadValue(sub.inheritColor);
                ar.LoadValue(sub.inheritSizeScale);
                if (!ar.IsValid() || trig >= static_cast<uint32_t>(ParticleEventTrigger::END))
                    return false;
                sub.trigger = static_cast<ParticleEventTrigger>(trig);
            }

            uint32_t sigCount = 0u;
            if (!ar.LoadCheckedCount(sigCount, MAX_PARTICLE_SIGNAL_RULES, sizeof(uint32_t) * 6u + sizeof(float) * 2u + 1u))
                return false;
            e.signals.resize(sigCount);
            for (auto &sig : e.signals) {
                std::string tagStr;
                uint32_t    trig = 0u, agg = 0u;
                if (!ar.LoadStringBounded(tagStr, 256u) || tagStr.empty() || tagStr.find('\0') != std::string::npos)
                    return false;
                ar.LoadValue(trig);
                ar.LoadValue(agg);
                ar.LoadValue(sig.minIntervalSeconds);
                ar.LoadValue(sig.maxSignalsPerFrame);
                ar.LoadValue(sig.intensityScale);
                ar.LoadValue(sig.referenceCount);
                if (!ar.LoadStringBounded(sig.payloadJson, 4096u) || trig >= static_cast<uint32_t>(ParticleSignalTrigger::END) ||
                    agg >= static_cast<uint32_t>(ParticleSignalAggregation::END))
                    return false;
                sig.tag         = Name(tagStr.c_str());
                sig.trigger     = static_cast<ParticleSignalTrigger>(trig);
                sig.aggregation = static_cast<ParticleSignalAggregation>(agg);
            }

            std::string err;
            if (!ar.IsValid() || !ValidateCompiledEmitter(e, err))
                return false;
            const uint64_t computed = HashCompiledEmitter(e);
            if (computed != e.hash)
                return false;
            return true;
        }
    } // namespace

    void ParticleEffectAssetData::Save(BinaryOutputArchive &ar) const
    {
        ar.SaveValue(MAGIC);
        ar.SaveValue(VERSION);
        ar.SaveValue(version);
        ar.SaveValue(sourceHash);
        ar.SaveValue(system.schemaVersion);
        ar.SaveValue(system.hash);
        SaveVec3(ar, system.settings.fixedBounds.min);
        SaveVec3(ar, system.settings.fixedBounds.max);
        ar.SaveValue(system.settings.lod.startDistance);
        ar.SaveValue(system.settings.lod.endDistance);
        ar.SaveValue(system.settings.lod.minRateScale);
        ar.SaveValue(system.settings.lod.cullDistance);
        ar.SaveValue(static_cast<uint32_t>(system.userParameters.size()));
        for (const auto &p : system.userParameters) {
            ar.SaveValue(p.name.GetStr());
            ar.SaveValue(static_cast<uint32_t>(p.type));
            ar.SaveValue(p.floatDefault);
            SaveVec3(ar, p.vec3Default);
            ar.SaveValue(p.colorDefault.r);
            ar.SaveValue(p.colorDefault.g);
            ar.SaveValue(p.colorDefault.b);
            ar.SaveValue(p.colorDefault.a);
            ar.SaveValue(p.boolDefault);
        }
        ar.SaveValue(static_cast<uint32_t>(system.emitters.size()));
        for (const auto &e : system.emitters)
            SaveEmitter(ar, e);
    }

    void ParticleEffectAssetData::Load(BinaryInputArchive &ar)
    {
        const auto fail = [&]() { ar.Invalidate(); };

        uint32_t magic = 0u, fileVer = 0u;
        ar.LoadValue(magic);
        ar.LoadValue(fileVer);
        if (!ar.IsValid() || magic != MAGIC || fileVer != VERSION) {
            fail();
            return;
        }

        ParticleEffectAssetData candidate;
        uint32_t                upCount = 0u, emCount = 0u;
        ar.LoadValue(candidate.version);
        ar.LoadValue(candidate.sourceHash);
        ar.LoadValue(candidate.system.schemaVersion);
        ar.LoadValue(candidate.system.hash);
        LoadVec3(ar, candidate.system.settings.fixedBounds.min);
        LoadVec3(ar, candidate.system.settings.fixedBounds.max);
        ar.LoadValue(candidate.system.settings.lod.startDistance);
        ar.LoadValue(candidate.system.settings.lod.endDistance);
        ar.LoadValue(candidate.system.settings.lod.minRateScale);
        ar.LoadValue(candidate.system.settings.lod.cullDistance);
        constexpr uint64_t minUserParamBytes = sizeof(uint32_t) * 2u + 1u + sizeof(float) * 8u + sizeof(bool);
        if (!ar.IsValid() || !ar.LoadCheckedCount(upCount, MAX_PARTICLE_USER_PARAMETERS, minUserParamBytes)) {
            fail();
            return;
        }
        candidate.system.userParameters.resize(upCount);
        for (auto &p : candidate.system.userParameters) {
            std::string name;
            uint32_t    type = 0u;
            if (!ar.LoadStringBounded(name, 256u) || name.empty() || name.find('\0') != std::string::npos) {
                fail();
                return;
            }
            ar.LoadValue(type);
            ar.LoadValue(p.floatDefault);
            LoadVec3(ar, p.vec3Default);
            ar.LoadValue(p.colorDefault.r);
            ar.LoadValue(p.colorDefault.g);
            ar.LoadValue(p.colorDefault.b);
            ar.LoadValue(p.colorDefault.a);
            ar.LoadValue(p.boolDefault);
            if (!ar.IsValid() || type >= static_cast<uint32_t>(ParticleUserParamType::END)) {
                fail();
                return;
            }
            p.name = Name(name.c_str());
            p.type = static_cast<ParticleUserParamType>(type);
        }
        if (!ar.LoadCheckedCount(emCount, MAX_PARTICLE_EMITTERS, sizeof(uint64_t) + sizeof(uint32_t) + 1u) || emCount == 0u) {
            fail();
            return;
        }
        candidate.system.emitters.resize(emCount);
        for (auto &e : candidate.system.emitters) {
            if (!LoadEmitter(ar, e)) {
                fail();
                return;
            }
        }
        std::string err;
        if (!ar.IsValid() || !ValidateCompiledSystem(candidate.system, err) || HashCompiledSystem(candidate.system) != candidate.system.hash) {
            fail();
            return;
        }
        candidate.valid = true;
        *this           = std::move(candidate);
    }

    bool RegisterParticleAssets(SerializationContext *context)
    {
        if (!RegisterParticleReflection(context))
            return false;
        const auto reg = context->Register<ParticleEffectAssetData>("ParticleEffectAssetData")
                             .BinLoad<&ParticleEffectAssetData::Load>()
                             .BinSave<&ParticleEffectAssetData::Save>();
        if (!reg.GetStatus())
            return false;
        AssetManager::Get()->RegisterAssetHandler<ParticleEffectAsset>();
        return true;
    }

} // namespace sky::particle
