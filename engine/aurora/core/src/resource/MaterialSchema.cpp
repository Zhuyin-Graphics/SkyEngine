#include <aurora/resource/MaterialSchema.h>

#include <core/hash/Fnv1a.h>

#include <algorithm>
#include <bit>
#include <set>
#include <string_view>

namespace sky::aurora {
    namespace {
        void MixU64(uint64_t &hash, uint64_t value) noexcept
        {
            for (uint32_t i = 0; i < 8; ++i) {
                hash ^= (value >> (8u * i)) & 0xFFu;
                hash *= FNVPrime64;
            }
        }

        void MixStr(uint64_t &hash, std::string_view value) noexcept
        {
            MixU64(hash, static_cast<uint64_t>(value.size()));
            hash = Fnv1a64(value, hash);
        }

        // Pure L0 classification matching ShaderMemberDataType without linking Aurora.RHI.Static.
        ShaderDataType ClassifyBlockMember(const ShaderBlockMember &member) noexcept
        {
            if (member.scalarBytes != 4) {
                return ShaderDataType::UNKNOWN;
            }
            if (member.kind == ShaderTypeKind::SCALAR && member.rows == 1 && member.cols == 1 && member.arrayCount == 0) {
                if (member.scalarType == ShaderScalarType::FLOAT) {
                    return ShaderDataType::FLOAT;
                }
                if (member.scalarType == ShaderScalarType::INT) {
                    return ShaderDataType::INT;
                }
                if (member.scalarType == ShaderScalarType::UINT) {
                    return ShaderDataType::UINT;
                }
                return ShaderDataType::UNKNOWN;
            }
            if (member.scalarType != ShaderScalarType::FLOAT) {
                return ShaderDataType::UNKNOWN;
            }
            if (member.kind == ShaderTypeKind::VECTOR && member.rows == 1 && member.arrayCount == 0) {
                if (member.cols == 2) {
                    return ShaderDataType::FLOAT2;
                }
                if (member.cols == 4) {
                    return ShaderDataType::FLOAT4;
                }
                return ShaderDataType::UNKNOWN;
            }
            if (member.kind == ShaderTypeKind::MATRIX && member.rows == 4 && member.cols == 4 && member.arrayCount == 0) {
                return ShaderDataType::MAT4;
            }
            if (member.kind == ShaderTypeKind::ARRAY && member.rows == 1 && member.cols == 4 && member.arrayCount > 0 && member.arrayCount <= 4096) {
                return ShaderDataType::FLOAT4_ARRAY;
            }
            return ShaderDataType::UNKNOWN;
        }

        uint32_t ExpectedDataSize(ShaderDataType type) noexcept
        {
            switch (type) {
            case ShaderDataType::FLOAT:
            case ShaderDataType::INT:
            case ShaderDataType::UINT: return 4u;
            case ShaderDataType::FLOAT2: return 8u;
            case ShaderDataType::FLOAT4: return 16u;
            case ShaderDataType::MAT4: return 64u;
            default: return 0u;
            }
        }

        bool ValidateVariantValueLocal(const ShaderVariantSchema::Entry &entry) noexcept
        {
            if (entry.bitWidth == 0 || entry.bitWidth > 32) {
                return false;
            }
            switch (entry.type) {
            case ShaderVariantType::BOOL: return entry.bitWidth == 1 && entry.defaultValue <= 1u;
            case ShaderVariantType::INT32: {
                const int64_t signedVal = std::bit_cast<int32_t>(entry.defaultValue);
                const int64_t limit     = int64_t{1} << (entry.bitWidth - 1);
                return signedVal >= -limit && signedVal < limit;
            }
            case ShaderVariantType::UINT32: return entry.bitWidth == 32 || entry.defaultValue < (uint32_t{1} << entry.bitWidth);
            default: return false;
            }
        }

        // Pure L0 validation matching ShaderVariantSchema::Validate without linking Aurora.Core.Static.
        bool ValidateVariantSchemaLocal(const ShaderVariantSchema &schema, std::string &error)
        {
            if (schema.totalBits > ShaderVariantSchema::kMaxLogicalBits || schema.entries.size() > ShaderVariantSchema::kMaxEntries ||
                schema.pipelineReservedBits > ShaderVariantSchema::kMaxLogicalBits) {
                error = "variant schema exceeds the logical metadata budget";
                return false;
            }
            if (schema.sources.size() > ShaderVariantSchema::kMaxEntries) {
                error = "variant sources exceed the metadata budget";
                return false;
            }
            std::set<Name> sourceNames;
            for (const auto &source : schema.sources) {
                if (source.name.Empty() || !sourceNames.insert(source.name).second ||
                    static_cast<uint32_t>(source.bitOffset) + source.bitWidth > schema.totalBits) {
                    error = "invalid or duplicate variant source";
                    return false;
                }
            }
            std::vector<std::pair<uint16_t, uint16_t>> intervals;
            intervals.reserve(schema.entries.size());
            std::set<Name> keys;
            for (const auto &entry : schema.entries) {
                if (entry.key.Empty() || !keys.insert(entry.key).second || !ValidateVariantValueLocal(entry)) {
                    error = "invalid or duplicate variant declaration";
                    return false;
                }
                if (entry.domain >= ShaderVariantDomain::END ||
                    (entry.domain == ShaderVariantDomain::VERTEX ? (!entry.vertexSemantics || entry.bitWidth != 1) : (entry.vertexSemantics != 0))) {
                    error = "invalid variant ownership metadata";
                    return false;
                }
                const auto srcIt = std::ranges::find(schema.sources, entry.source, &ShaderVariantSchema::Source::name);
                if (srcIt == schema.sources.end()) {
                    error = "variant entry references unknown source";
                    return false;
                }
                const uint32_t abs = static_cast<uint32_t>(srcIt->bitOffset) + entry.bitOffset;
                const uint32_t end = abs + entry.bitWidth;
                if (end > schema.totalBits || static_cast<uint32_t>(entry.bitOffset) + entry.bitWidth > srcIt->bitWidth) {
                    error = "variant entry exceeds schema total bits";
                    return false;
                }
                intervals.emplace_back(static_cast<uint16_t>(abs), static_cast<uint16_t>(end));
            }
            std::ranges::sort(intervals);
            for (size_t i = 1; i < intervals.size(); ++i) {
                if (intervals[i].first < intervals[i - 1].second) {
                    error = "variant entries overlap";
                    return false;
                }
            }
            return true;
        }

        uint64_t ComputeSet2Fingerprint(const MaterialSet2Layout &layout) noexcept
        {
            uint64_t hash = FNVOffsetBias64;
            MixU64(hash, MaterialSchema::kVersion);
            MixU64(hash, layout.uniformBinding);
            MixU64(hash, layout.uniformByteSize);
            MixU64(hash, static_cast<uint64_t>(layout.fields.size()));
            for (const auto &field : layout.fields) {
                MixStr(hash, field.name.GetStr());
                MixU64(hash, static_cast<uint64_t>(field.dataType));
                MixU64(hash, field.byteOffset);
                MixU64(hash, field.byteSize);
                MixU64(hash, field.arrayCount);
            }
            MixU64(hash, static_cast<uint64_t>(layout.textures.size()));
            for (const auto &tex : layout.textures) {
                MixStr(hash, tex.name.GetStr());
                MixU64(hash, tex.binding);
                MixU64(hash, static_cast<uint64_t>(tex.expectedType.dimension));
                MixU64(hash, static_cast<uint64_t>(tex.expectedType.scalarType));
                MixU64(hash, tex.expectedType.components);
                MixU64(hash, tex.expectedType.arrayed ? 1u : 0u);
                MixU64(hash, tex.expectedType.multisampled ? 1u : 0u);
                MixU64(hash, static_cast<uint64_t>(tex.fallback));
                MixU64(hash, tex.bindlessUniformOffset);
            }
            MixU64(hash, static_cast<uint64_t>(layout.samplers.size()));
            for (const auto &samp : layout.samplers) {
                MixStr(hash, samp.name.GetStr());
                MixU64(hash, samp.binding);
                MixU64(hash, static_cast<uint64_t>(samp.expectedType));
                MixU64(hash, samp.bindlessUniformOffset);
            }
            return hash == 0 ? 1ull : hash;
        }

        void SortSet2Layout(MaterialSet2Layout &layout)
        {
            std::ranges::sort(layout.fields, [](const MaterialFieldLayout &a, const MaterialFieldLayout &b) {
                if (a.byteOffset != b.byteOffset) {
                    return a.byteOffset < b.byteOffset;
                }
                return a.name.GetStr() < b.name.GetStr();
            });
            std::ranges::sort(layout.textures, [](const MaterialTextureSlotDesc &a, const MaterialTextureSlotDesc &b) {
                if (a.binding != b.binding) {
                    return a.binding < b.binding;
                }
                return a.name.GetStr() < b.name.GetStr();
            });
            std::ranges::sort(layout.samplers, [](const MaterialSamplerSlotDesc &a, const MaterialSamplerSlotDesc &b) {
                if (a.binding != b.binding) {
                    return a.binding < b.binding;
                }
                return a.name.GetStr() < b.name.GetStr();
            });
        }

        bool IsLayoutEmpty(const MaterialSet2Layout &layout) noexcept
        {
            return layout.uniformBinding == UINT32_MAX && layout.uniformByteSize == 0 && layout.fields.empty() && layout.textures.empty() &&
                   layout.samplers.empty();
        }
    } // namespace

    const MaterialFieldLayout *MaterialSet2Layout::FindField(Name name) const noexcept
    {
        if (name.Empty()) {
            return nullptr;
        }
        for (const auto &field : fields) {
            if (field.name == name) {
                return &field;
            }
        }
        const std::string_view query = name.GetStr();
        if (query.find('.') != std::string_view::npos) {
            return nullptr;
        }
        const MaterialFieldLayout *matched = nullptr;
        for (const auto &field : fields) {
            const std::string_view full = field.name.GetStr();
            const size_t           dot  = full.rfind('.');
            if (dot != std::string_view::npos && full.substr(dot + 1) == query) {
                if (matched != nullptr) {
                    return nullptr;
                }
                matched = &field;
            }
        }
        return matched;
    }

    const MaterialTextureSlotDesc *MaterialSet2Layout::FindTexture(Name name) const noexcept
    {
        if (name.Empty()) {
            return nullptr;
        }
        for (const auto &tex : textures) {
            if (tex.name == name) {
                return &tex;
            }
        }
        return nullptr;
    }

    const MaterialSamplerSlotDesc *MaterialSet2Layout::FindSampler(Name name) const noexcept
    {
        if (name.Empty()) {
            return nullptr;
        }
        for (const auto &samp : samplers) {
            if (samp.name == name) {
                return &samp;
            }
        }
        return nullptr;
    }

    bool BuildMaterialSet2Layout(const ShaderReflection &reflection, MaterialSet2Layout &out, std::string &error)
    {
        const auto fail = [&](std::string message) {
            error = std::move(message);
            return false;
        };

        const auto &decls  = !reflection.declarations.empty() ? reflection.declarations : reflection.resources;
        const auto &blocks = !reflection.declaredBlocks.empty() ? reflection.declaredBlocks : reflection.blocks;

        MaterialSet2Layout    candidate;
        uint32_t              uboCount = 0;
        std::set<uint32_t>    seenBindings;
        std::set<std::string> seenNames;

        for (const auto &resource : decls) {
            if (resource.set != 2) {
                continue;
            }
            if (resource.name.empty()) {
                return fail("Material Set-2 resource declaration has an empty name");
            }
            if (resource.count != 1 || resource.descriptorArray) {
                return fail("Material descriptor arrays are unsupported: " + resource.name);
            }
            if (!seenBindings.insert(resource.binding).second) {
                return fail("Duplicate Set-2 resource binding: " + resource.name);
            }
            if (!seenNames.insert(resource.name).second) {
                return fail("Colliding Set-2 resource name: " + resource.name);
            }

            if (resource.type == ShaderResourceType::UNIFORM_BUFFER || resource.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC) {
                if (++uboCount > 1) {
                    return fail("A Material program family permits at most one logical Group 2 cbuffer");
                }
                const auto blockIt = std::ranges::find_if(
                    blocks, [&](const ShaderBlockLayout &blk) { return blk.set == 2 && blk.binding == resource.binding; });
                if (blockIt == blocks.end()) {
                    return fail("Declared Set-2 uniform buffer is missing its block layout: " + resource.name);
                }
                if (blockIt->size == 0 || blockIt->size > 65536u) {
                    return fail("Set-2 uniform buffer size out of bounds: " + resource.name);
                }

                candidate.uniformBinding  = resource.binding;
                candidate.uniformByteSize = blockIt->size;

                std::set<std::string>                      memberNames;
                std::vector<std::pair<uint32_t, uint32_t>> byteRanges;
                byteRanges.reserve(blockIt->members.size());

                for (const auto &member : blockIt->members) {
                    if (member.name.empty()) {
                        return fail("Set-2 uniform member has an empty name");
                    }
                    const ShaderDataType dataType = ClassifyBlockMember(member);
                    if (dataType == ShaderDataType::UNKNOWN || dataType == ShaderDataType::FLOAT4_ARRAY) {
                        return fail("Unsupported material field shape: " + resource.name + "." + member.name);
                    }
                    const uint32_t minSize   = ExpectedDataSize(dataType);
                    const uint32_t fieldSize = member.size != 0 ? member.size : minSize;
                    if (fieldSize < minSize || member.offset > blockIt->size || fieldSize > blockIt->size - member.offset) {
                        return fail("Set-2 uniform field exceeds declared block bounds: " + resource.name + "." + member.name);
                    }
                    if (!memberNames.insert(member.name).second) {
                        return fail("Duplicate Set-2 uniform member name: " + member.name);
                    }
                    const std::string canonicalName = resource.name + "." + member.name;
                    if (!seenNames.insert(canonicalName).second) {
                        return fail("Colliding Set-2 field name: " + canonicalName);
                    }
                    byteRanges.emplace_back(member.offset, member.offset + fieldSize);
                    candidate.fields.push_back(MaterialFieldLayout{
                        .name       = Name(canonicalName.c_str()),
                        .dataType   = dataType,
                        .byteOffset = member.offset,
                        .byteSize   = fieldSize,
                        .arrayCount = member.arrayCount > 0 ? member.arrayCount : 1u,
                    });
                }
                std::ranges::sort(byteRanges);
                for (size_t i = 1; i < byteRanges.size(); ++i) {
                    if (byteRanges[i].first < byteRanges[i - 1].second) {
                        return fail("Set-2 uniform fields have overlapping byte ranges");
                    }
                }
            } else if (resource.type == ShaderResourceType::SAMPLED_IMAGE) {
                if (resource.texture.dimension != ShaderTextureDimension::D2 || resource.texture.scalarType != ShaderScalarType::FLOAT ||
                    resource.texture.components != 4 || resource.texture.arrayed || resource.texture.multisampled) {
                    return fail("Material textures require ordinary float4 Texture2D declarations: " + resource.name);
                }
                candidate.textures.push_back(MaterialTextureSlotDesc{
                    .name                  = Name(resource.name.c_str()),
                    .binding               = resource.binding,
                    .expectedType          = resource.texture,
                    .fallback              = FallbackTextureKind::WHITE,
                    .bindlessUniformOffset = UINT32_MAX,
                });
            } else if (resource.type == ShaderResourceType::SAMPLER && resource.sampler == ShaderSamplerType::REGULAR) {
                candidate.samplers.push_back(MaterialSamplerSlotDesc{
                    .name                  = Name(resource.name.c_str()),
                    .binding               = resource.binding,
                    .expectedType          = resource.sampler,
                    .bindlessUniformOffset = UINT32_MAX,
                });
            } else {
                return fail("Unsupported material resource: " + resource.name);
            }
        }

        SortSet2Layout(candidate);
        candidate.layoutFingerprint = ComputeSet2Fingerprint(candidate);
        out                         = std::move(candidate);
        return true;
    }

    bool BuildMaterialSchema(const ShaderReflection &reflection, const ShaderVariantSchema &options, MaterialSchema &out, std::string &error)
    {
        if (!ValidateVariantSchemaLocal(options, error)) {
            return false;
        }
        MaterialSet2Layout layout;
        if (!BuildMaterialSet2Layout(reflection, layout, error)) {
            return false;
        }

        const auto &decls = !reflection.declarations.empty() ? reflection.declarations : reflection.resources;
        const auto  findOwner = [&](uint32_t binding) -> std::string {
            for (const auto &res : decls) {
                if (res.set == 2 && res.binding == binding) {
                    return res.declarationOwner;
                }
            }
            return {};
        };

        MaterialSchema candidate;
        candidate.set2Layout = std::move(layout);

        const std::string uboOwner =
            candidate.set2Layout.uniformBinding != UINT32_MAX ? findOwner(candidate.set2Layout.uniformBinding) : std::string{};
        for (const auto &field : candidate.set2Layout.fields) {
            candidate.keys.push_back(MaterialKey{
                .name       = std::string(field.name.GetStr()),
                .owner      = uboOwner,
                .kind       = MaterialKeyKind::FIELD,
                .dataType   = field.dataType,
                .arrayCount = field.arrayCount > 1u ? field.arrayCount : 0u,
            });
        }
        for (const auto &tex : candidate.set2Layout.textures) {
            candidate.keys.push_back(MaterialKey{
                .name    = std::string(tex.name.GetStr()),
                .owner   = findOwner(tex.binding),
                .kind    = MaterialKeyKind::TEXTURE,
                .texture = tex.expectedType,
            });
        }
        for (const auto &samp : candidate.set2Layout.samplers) {
            candidate.keys.push_back(MaterialKey{
                .name    = std::string(samp.name.GetStr()),
                .owner   = findOwner(samp.binding),
                .kind    = MaterialKeyKind::SAMPLER,
                .sampler = samp.expectedType,
            });
        }
        for (const auto &entry : options.entries) {
            if (entry.domain == ShaderVariantDomain::SHADER) {
                candidate.keys.push_back(MaterialKey{
                    .name          = std::string(entry.key.GetStr()),
                    .kind          = MaterialKeyKind::OPTION,
                    .optionType    = entry.type,
                    .optionWidth   = entry.bitWidth,
                    .optionDefault = entry.defaultValue,
                });
            }
        }

        std::ranges::sort(candidate.keys, {}, &MaterialKey::name);
        for (size_t i = 1; i < candidate.keys.size(); ++i) {
            if (candidate.keys[i - 1].name == candidate.keys[i].name) {
                error = "Material parameter and option keys collide: " + candidate.keys[i].name;
                return false;
            }
        }
        out = std::move(candidate);
        return true;
    }

    bool MergeMaterialSchemas(const MaterialSchema &input, MaterialSchema &output, std::string &error)
    {
        auto candidate = output;
        for (const auto &key : input.keys) {
            const auto found = std::ranges::find(candidate.keys, key.name, &MaterialKey::name);
            if (found == candidate.keys.end()) {
                candidate.keys.push_back(key);
            } else if (*found != key) {
                error = "Material techniques disagree on logical key: " + key.name;
                return false;
            }
        }
        std::ranges::sort(candidate.keys, {}, &MaterialKey::name);

        if (!IsLayoutEmpty(input.set2Layout)) {
            if (IsLayoutEmpty(candidate.set2Layout)) {
                candidate.set2Layout = input.set2Layout;
            } else if (candidate.set2Layout != input.set2Layout) {
                auto merged = candidate.set2Layout;
                if (input.set2Layout.uniformBinding != UINT32_MAX) {
                    if (merged.uniformBinding == UINT32_MAX) {
                        merged.uniformBinding  = input.set2Layout.uniformBinding;
                        merged.uniformByteSize = input.set2Layout.uniformByteSize;
                        merged.fields          = input.set2Layout.fields;
                    } else if (merged.uniformBinding != input.set2Layout.uniformBinding ||
                               merged.uniformByteSize != input.set2Layout.uniformByteSize || merged.fields != input.set2Layout.fields) {
                        error = "Material techniques disagree on Set-2 uniform block layout";
                        return false;
                    }
                }
                for (const auto &tex : input.set2Layout.textures) {
                    const auto existing = std::ranges::find(merged.textures, tex.name, &MaterialTextureSlotDesc::name);
                    if (existing == merged.textures.end()) {
                        if (std::ranges::any_of(merged.textures, [&](const auto &t) { return t.binding == tex.binding; })) {
                            error = "Material techniques disagree on Set-2 texture binding";
                            return false;
                        }
                        merged.textures.push_back(tex);
                    } else if (*existing != tex) {
                        error = "Material techniques disagree on Set-2 texture slot: " + std::string(tex.name.GetStr());
                        return false;
                    }
                }
                for (const auto &samp : input.set2Layout.samplers) {
                    const auto existing = std::ranges::find(merged.samplers, samp.name, &MaterialSamplerSlotDesc::name);
                    if (existing == merged.samplers.end()) {
                        if (std::ranges::any_of(merged.samplers, [&](const auto &s) { return s.binding == samp.binding; })) {
                            error = "Material techniques disagree on Set-2 sampler binding";
                            return false;
                        }
                        merged.samplers.push_back(samp);
                    } else if (*existing != samp) {
                        error = "Material techniques disagree on Set-2 sampler slot: " + std::string(samp.name.GetStr());
                        return false;
                    }
                }
                SortSet2Layout(merged);
                merged.layoutFingerprint = ComputeSet2Fingerprint(merged);
                candidate.set2Layout     = std::move(merged);
            }
        }

        output = std::move(candidate);
        return true;
    }
} // namespace sky::aurora
