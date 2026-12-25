#include <aurora/pipeline/MaterialBindingCache.h>

#include <algorithm>

namespace sky::aurora {

    void MaterialBindingCache::BeginFrame(uint64_t graphId, uint32_t deviceEpoch) noexcept
    {
        currentGraphId = graphId;
        if (deviceEpoch != 0u && currentDeviceEpoch != 0u && deviceEpoch != currentDeviceEpoch) {
            entries.clear();
            stats.cachedEntries = 0u;
        }
        if (deviceEpoch != 0u) {
            currentDeviceEpoch = deviceEpoch;
        }
    }

    void MaterialBindingCache::Reset() noexcept
    {
        currentGraphId     = 0;
        currentDeviceEpoch = 0;
        entries.clear();
        stats = {};
    }

    MaterialBindingCache::Stats MaterialBindingCache::GetStats() const noexcept
    {
        return stats;
    }

    std::variant<FrameError, RasterBindingDraft> MaterialBindingCache::BuildFilteredDraft(std::span<const ActiveSlot> activeSlots,
                                                                                          const MaterialBindingQuery &query)
    {
        RasterBindingDraft draft;
        for (const auto &slot : activeSlots) {
            if (slot.type == ShaderResourceType::UNIFORM_BUFFER || slot.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC) {
                if (query.uniformBinding != slot.binding || query.paramBuffer.graph == 0u || query.paramBuffer.index == UINT32_MAX ||
                    query.paramSize == 0u) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing or invalid active Set-2 material uniform buffer"};
                }
                const bool dynamic = (slot.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC);
                draft.uniforms.push_back(RasterUniformBinding{
                    2u,
                    slot.binding,
                    RasterBufferRange{query.paramBuffer, dynamic ? 0u : static_cast<uint64_t>(query.paramOffset), query.paramSize},
                    dynamic ? query.paramOffset : 0u,
                });
            } else if (slot.type == ShaderResourceType::SAMPLED_IMAGE) {
                const auto it = std::ranges::find_if(query.textures, [&](const auto &p) { return p.first == slot.binding; });
                if (it == query.textures.end() || it->second.graph == 0u || it->second.index == UINT32_MAX) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing active Set-2 material texture binding"};
                }
                draft.images.push_back(RasterImageBinding{2u, slot.binding, it->second, {}, false});
            } else if (slot.type == ShaderResourceType::SAMPLER) {
                const auto it = std::ranges::find_if(query.samplers, [&](const auto &p) { return p.first == slot.binding; });
                if (it == query.samplers.end() || !it->second.IsValid()) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing active Set-2 material sampler binding"};
                }
                draft.samplers.push_back(RasterSamplerBinding{2u, slot.binding, it->second});
            } else {
                return FrameError{FrameErrorCode::UNSUPPORTED, "Unsupported active Set-2 material resource type"};
            }
        }
        return draft;
    }

    void MaterialBindingCache::EvictIfFull(uint64_t activeGraphId) noexcept
    {
        if (entries.size() < kMaxEntries) {
            return;
        }
        for (auto it = entries.begin(); it != entries.end();) {
            if (it->second.graphId != activeGraphId) {
                it = entries.erase(it);
            } else {
                ++it;
            }
        }
        if (entries.size() >= kMaxEntries && !entries.empty()) {
            entries.erase(entries.begin());
        }
        stats.cachedEntries = static_cast<uint32_t>(entries.size());
    }

    std::variant<FrameError, FrameBindingGroupUse> MaterialBindingCache::Resolve(FrameGraphServices &services, const MaterialBindingQuery &query)
    {
        if (!query.shader.IsValid() || !query.instance.IsValid()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "MaterialBindingCache requires valid shader and instance handles"};
        }
        if (query.usesBindless) {
            ++stats.bindlessBypasses;
            return FrameBindingGroupUse{};
        }

        const uint64_t servicesGraphId  = services.GetGraphId();
        const uint64_t effectiveGraphId = servicesGraphId != 0u ? servicesGraphId : currentGraphId;
        const uint32_t effectiveEpoch   = currentDeviceEpoch != 0u ? currentDeviceEpoch
                                                                   : (services.GetDeviceEpoch() != 0u ? services.GetDeviceEpoch() : query.shader.epoch);

        const CacheKey key{query.shader.index, query.shader.generation, query.shader.epoch, query.instance.index, query.instance.generation};
        if (const auto it = entries.find(key); it != entries.end()) {
            auto &entry = it->second;
            if (entry.deviceEpoch == effectiveEpoch && entry.activeSlots.empty()) {
                entry.graphId = effectiveGraphId;
                ++stats.emptySetBypasses;
                return FrameBindingGroupUse{};
            }
            if (entry.instanceVersion == query.instanceVersion && entry.templateVersion == query.templateVersion &&
                entry.textureVersionHash == query.textureVersionHash && entry.deviceEpoch == effectiveEpoch) {
                const bool sameGraphHandles =
                    entry.graphId == effectiveGraphId && entry.lastParamBuffer == query.paramBuffer &&
                    entry.lastParamOffset == query.paramOffset && entry.lastParamSize == query.paramSize &&
                    entry.lastUniformBinding == query.uniformBinding &&
                    std::equal(entry.lastTextures.begin(), entry.lastTextures.end(), query.textures.begin(), query.textures.end()) &&
                    std::equal(entry.lastSamplers.begin(), entry.lastSamplers.end(), query.samplers.begin(), query.samplers.end());
                if (sameGraphHandles) {
                    ++stats.hits;
                    return entry.group;
                }
                // Cross-frame hit: refresh graph-local handles with cached active-slot filter without re-reflecting.
                auto draftRes = BuildFilteredDraft(entry.activeSlots, query);
                if (const auto *error = std::get_if<FrameError>(&draftRes)) {
                    return *error;
                }
                auto interned = services.InternBindingGroup(query.shader, 2u, std::move(std::get<RasterBindingDraft>(draftRes)));
                if (const auto *error = std::get_if<FrameError>(&interned)) {
                    return *error;
                }
                entry.graphId            = effectiveGraphId;
                entry.lastParamBuffer    = query.paramBuffer;
                entry.lastParamOffset    = query.paramOffset;
                entry.lastParamSize      = query.paramSize;
                entry.lastUniformBinding = query.uniformBinding;
                entry.lastTextures.assign(query.textures.begin(), query.textures.end());
                entry.lastSamplers.assign(query.samplers.begin(), query.samplers.end());
                entry.group = std::get<FrameBindingGroupUse>(std::move(interned));
                ++stats.hits;
                return entry.group;
            }
        }

        const auto reflection = services.GetShaderReflection(query.shader);
        if (!reflection) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader reflection unavailable for MaterialBindingCache"};
        }
        std::vector<ActiveSlot> activeSlots;
        for (const auto &res : reflection->resources) {
            if (res.set == 2u) {
                activeSlots.push_back(ActiveSlot{res.binding, res.type});
            }
        }
        if (activeSlots.empty()) {
            if (!entries.contains(key)) {
                EvictIfFull(effectiveGraphId);
            }
            CacheEntry emptyEntry;
            emptyEntry.instanceVersion    = query.instanceVersion;
            emptyEntry.templateVersion    = query.templateVersion;
            emptyEntry.textureVersionHash = query.textureVersionHash;
            emptyEntry.deviceEpoch        = effectiveEpoch;
            emptyEntry.graphId            = effectiveGraphId;
            entries[key]                  = std::move(emptyEntry);
            stats.cachedEntries           = static_cast<uint32_t>(entries.size());
            ++stats.emptySetBypasses;
            return FrameBindingGroupUse{};
        }

        auto draftRes = BuildFilteredDraft(activeSlots, query);
        if (const auto *error = std::get_if<FrameError>(&draftRes)) {
            return *error;
        }
        auto interned = services.InternBindingGroup(query.shader, 2u, std::move(std::get<RasterBindingDraft>(draftRes)));
        if (const auto *error = std::get_if<FrameError>(&interned)) {
            return *error;
        }

        CacheEntry entry;
        entry.instanceVersion    = query.instanceVersion;
        entry.templateVersion    = query.templateVersion;
        entry.textureVersionHash = query.textureVersionHash;
        entry.deviceEpoch        = effectiveEpoch;
        entry.graphId            = effectiveGraphId;
        entry.activeSlots        = std::move(activeSlots);
        entry.lastParamBuffer    = query.paramBuffer;
        entry.lastParamOffset    = query.paramOffset;
        entry.lastParamSize      = query.paramSize;
        entry.lastUniformBinding = query.uniformBinding;
        entry.lastTextures.assign(query.textures.begin(), query.textures.end());
        entry.lastSamplers.assign(query.samplers.begin(), query.samplers.end());
        entry.group = std::get<FrameBindingGroupUse>(std::move(interned));

        if (!entries.contains(key)) {
            EvictIfFull(effectiveGraphId);
        }
        auto &stored        = entries[key];
        stored              = std::move(entry);
        stats.cachedEntries = static_cast<uint32_t>(entries.size());
        ++stats.misses;
        return stored.group;
    }

} // namespace sky::aurora
