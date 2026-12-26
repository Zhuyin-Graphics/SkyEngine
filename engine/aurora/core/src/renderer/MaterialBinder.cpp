#include <aurora/renderer/MaterialBinder.h>

#include <core/hash/Fnv1a.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace sky::aurora {
    namespace {
        void MixU64(uint64_t &hash, uint64_t value) noexcept
        {
            for (uint32_t i = 0; i < 8; ++i) {
                hash ^= (value >> (8u * i)) & 0xFFu;
                hash *= FNVPrime64;
            }
        }

        uint32_t ExpectedValueByteSize(ShaderDataType type) noexcept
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

        bool IsFloatType(ShaderDataType type) noexcept
        {
            return type == ShaderDataType::FLOAT || type == ShaderDataType::FLOAT2 || type == ShaderDataType::FLOAT4 || type == ShaderDataType::MAT4;
        }

        bool ValidateFieldValue(const MaterialFieldLayout &field, const ShaderDataValue &value, std::string &error)
        {
            if (value.type != field.dataType) {
                error = "Material field type mismatch: " + std::string(field.name.GetStr());
                return false;
            }
            const uint32_t expectedBytes = ExpectedValueByteSize(value.type);
            if (expectedBytes == 0 || value.count != 0 || value.bytes.size() != expectedBytes ||
                (value.matrixLayout != ShaderMatrixLayout::COLUMN_MAJOR && value.matrixLayout != ShaderMatrixLayout::ROW_MAJOR)) {
                error = "Material field value has invalid byte size or shape: " + std::string(field.name.GetStr());
                return false;
            }
            if (field.byteSize < expectedBytes) {
                error = "Material field layout byte size is smaller than value size: " + std::string(field.name.GetStr());
                return false;
            }
            if (IsFloatType(value.type)) {
                const size_t floatCount = expectedBytes / sizeof(float);
                for (size_t i = 0; i < floatCount; ++i) {
                    float lane = 0.f;
                    std::memcpy(&lane, value.bytes.data() + i * sizeof(float), sizeof(float));
                    if (!std::isfinite(lane)) {
                        error = "Material field contains non-finite float value: " + std::string(field.name.GetStr());
                        return false;
                    }
                }
            }
            return true;
        }

        void WriteU32LittleEndian(std::vector<uint8_t> &bytes, uint32_t offset, uint32_t value) noexcept
        {
            bytes[offset + 0] = static_cast<uint8_t>(value & 0xFFu);
            bytes[offset + 1] = static_cast<uint8_t>((value >> 8u) & 0xFFu);
            bytes[offset + 2] = static_cast<uint8_t>((value >> 16u) & 0xFFu);
            bytes[offset + 3] = static_cast<uint8_t>((value >> 24u) & 0xFFu);
        }

        bool WriteFieldToBytes(const MaterialFieldLayout &field, const ShaderDataValue &value, std::vector<uint8_t> &uniformBytes, std::string &error)
        {
            if (!ValidateFieldValue(field, value, error)) {
                return false;
            }
            if (field.byteOffset > uniformBytes.size() || value.bytes.size() > uniformBytes.size() - field.byteOffset) {
                error = "Material field offset exceeds uniform buffer size: " + std::string(field.name.GetStr());
                return false;
            }
            std::memcpy(uniformBytes.data() + field.byteOffset, value.bytes.data(), value.bytes.size());
            return true;
        }

        MaterialParamTextureBinding *FindBlobTextureByBinding(MaterialParamBlob &blob, uint32_t binding) noexcept
        {
            for (auto &entry : blob.textures) {
                if (entry.binding == binding) {
                    return &entry;
                }
            }
            return nullptr;
        }

        const MaterialParamTextureBinding *FindBlobTextureByBinding(const MaterialParamBlob &blob, uint32_t binding) noexcept
        {
            for (const auto &entry : blob.textures) {
                if (entry.binding == binding) {
                    return &entry;
                }
            }
            return nullptr;
        }

        MaterialParamSamplerBinding *FindBlobSamplerByBinding(MaterialParamBlob &blob, uint32_t binding) noexcept
        {
            for (auto &entry : blob.samplers) {
                if (entry.binding == binding) {
                    return &entry;
                }
            }
            return nullptr;
        }

        const MaterialParamSamplerBinding *FindBlobSamplerByBinding(const MaterialParamBlob &blob, uint32_t binding) noexcept
        {
            for (const auto &entry : blob.samplers) {
                if (entry.binding == binding) {
                    return &entry;
                }
            }
            return nullptr;
        }

        enum class BlobReadStatus : uint8_t { ABSENT, VALID, NON_FINITE, END };

        bool ReadBlobFloatRaw(const MaterialSet2Layout &layout, const MaterialParamBlob &blob, Name name, float &out) noexcept
        {
            const auto *field = layout.FindField(name);
            if (!field || field->dataType != ShaderDataType::FLOAT || field->byteOffset > blob.uniformBytes.size() ||
                blob.uniformBytes.size() - field->byteOffset < sizeof(float)) {
                return false;
            }
            std::memcpy(&out, blob.uniformBytes.data() + field->byteOffset, sizeof(float));
            return true;
        }

        bool ReadBlobFloat4Raw(const MaterialSet2Layout &layout, const MaterialParamBlob &blob, Name name, Vector4 &out) noexcept
        {
            const auto *field = layout.FindField(name);
            if (!field || field->dataType != ShaderDataType::FLOAT4 || field->byteOffset > blob.uniformBytes.size() ||
                blob.uniformBytes.size() - field->byteOffset < sizeof(Vector4)) {
                return false;
            }
            std::memcpy(&out, blob.uniformBytes.data() + field->byteOffset, sizeof(Vector4));
            return true;
        }

        BlobReadStatus ReadBlobFloatChecked(const MaterialSet2Layout &layout, const MaterialParamBlob &blob, Name name, float &out) noexcept
        {
            float value = 0.f;
            if (!ReadBlobFloatRaw(layout, blob, name, value)) {
                return BlobReadStatus::ABSENT;
            }
            if (!std::isfinite(value)) {
                return BlobReadStatus::NON_FINITE;
            }
            out = value;
            return BlobReadStatus::VALID;
        }

        BlobReadStatus ReadBlobFloat4Checked(const MaterialSet2Layout &layout, const MaterialParamBlob &blob, Name name, Vector4 &out) noexcept
        {
            Vector4 value{};
            if (!ReadBlobFloat4Raw(layout, blob, name, value)) {
                return BlobReadStatus::ABSENT;
            }
            for (const float lane : value.v) {
                if (!std::isfinite(lane)) {
                    return BlobReadStatus::NON_FINITE;
                }
            }
            out = value;
            return BlobReadStatus::VALID;
        }

        FrameError InvalidArg(std::string message) noexcept
        {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, std::move(message), {}};
        }
    } // namespace

    std::variant<FrameError, MaterialParamBlob>
    MaterialBinder::PackDefaultBlob(const MaterialSet2Layout                       &layout,
                                    const MaterialOverrideInput                    &defaults,
                                    const std::function<uint32_t(TextureResHandle)> &resolveBindlessTex,
                                    const std::function<uint32_t(SamplerHandle)>   &resolveBindlessSampler) noexcept
    {
        if (!defaults.optionOverrides.empty()) {
            return InvalidArg("Material overrides cannot contain static shader option overrides");
        }
        if (layout.uniformByteSize > 65536u) {
            return InvalidArg("Material Set-2 uniform block exceeds maximum size");
        }

        MaterialParamBlob blob;
        blob.layoutFingerprint = layout.layoutFingerprint;
        blob.uniformBytes.assign(layout.uniformByteSize, 0u);
        blob.textures.reserve(layout.textures.size());
        for (const auto &tex : layout.textures) {
            blob.textures.push_back(MaterialParamTextureBinding{
                .binding               = tex.binding,
                .texture               = {},
                .fallback              = tex.fallback,
                .bindlessUniformOffset = tex.bindlessUniformOffset,
            });
        }
        blob.samplers.reserve(layout.samplers.size());
        for (const auto &samp : layout.samplers) {
            blob.samplers.push_back(MaterialParamSamplerBinding{
                .binding               = samp.binding,
                .sampler               = {},
                .bindlessUniformOffset = samp.bindlessUniformOffset,
            });
        }

        std::string error;
        for (const auto &[fieldName, value] : defaults.fields) {
            const auto *field = layout.FindField(fieldName);
            if (!field) {
                return InvalidArg("Unknown material field: " + std::string(fieldName.GetStr()));
            }
            if (!WriteFieldToBytes(*field, value, blob.uniformBytes, error)) {
                return InvalidArg(std::move(error));
            }
        }

        for (const auto &[texName, texHandle] : defaults.textures) {
            const auto *slotDesc = layout.FindTexture(texName);
            if (!slotDesc) {
                return InvalidArg("Unknown material texture slot: " + std::string(texName.GetStr()));
            }
            auto *binding = FindBlobTextureByBinding(blob, slotDesc->binding);
            if (!binding) {
                return InvalidArg("Material texture slot binding not present in blob");
            }
            binding->texture = texHandle;
        }

        for (const auto &[sampName, sampHandle] : defaults.samplers) {
            const auto *slotDesc = layout.FindSampler(sampName);
            if (!slotDesc) {
                return InvalidArg("Unknown material sampler slot: " + std::string(sampName.GetStr()));
            }
            auto *binding = FindBlobSamplerByBinding(blob, slotDesc->binding);
            if (!binding) {
                return InvalidArg("Material sampler slot binding not present in blob");
            }
            binding->sampler = sampHandle;
        }

        if (resolveBindlessTex) {
            for (const auto &binding : blob.textures) {
                if (binding.bindlessUniformOffset != UINT32_MAX && binding.bindlessUniformOffset <= blob.uniformBytes.size() &&
                    blob.uniformBytes.size() - binding.bindlessUniformOffset >= sizeof(uint32_t)) {
                    const uint32_t idx = resolveBindlessTex(binding.texture);
                    WriteU32LittleEndian(blob.uniformBytes, binding.bindlessUniformOffset, idx);
                }
            }
        }
        if (resolveBindlessSampler) {
            for (const auto &binding : blob.samplers) {
                if (binding.bindlessUniformOffset != UINT32_MAX && binding.bindlessUniformOffset <= blob.uniformBytes.size() &&
                    blob.uniformBytes.size() - binding.bindlessUniformOffset >= sizeof(uint32_t)) {
                    const uint32_t idx = resolveBindlessSampler(binding.sampler);
                    WriteU32LittleEndian(blob.uniformBytes, binding.bindlessUniformOffset, idx);
                }
            }
        }

        blob.contentHash = ComputeContentHash(blob);
        return blob;
    }

    std::variant<FrameError, MaterialBindOutput>
    MaterialBinder::PackInstance(const MaterialSchema                           &schema,
                                 const MaterialParamBlob                        &templateDefaultBlob,
                                 const MaterialOverrideInput                    &overrides,
                                 const MaterialRenderState                      &opaqueRenderState,
                                 const std::function<uint32_t(TextureResHandle)> &resolveBindlessTex,
                                 const std::function<uint32_t(SamplerHandle)>   &resolveBindlessSampler) noexcept
    {
        if (!overrides.optionOverrides.empty()) {
            return InvalidArg("MaterialInstance cannot override static shader options");
        }
        const auto &layout = schema.set2Layout;
        if (templateDefaultBlob.layoutFingerprint != layout.layoutFingerprint ||
            templateDefaultBlob.uniformBytes.size() != layout.uniformByteSize ||
            templateDefaultBlob.textures.size() != layout.textures.size() ||
            templateDefaultBlob.samplers.size() != layout.samplers.size()) {
            return InvalidArg("Template default blob does not match MaterialSchema Set-2 layout");
        }

        MaterialParamBlob blob = templateDefaultBlob;
        std::string       error;

        for (const auto &[fieldName, value] : overrides.fields) {
            const auto *field = layout.FindField(fieldName);
            if (!field) {
                return InvalidArg("Unknown material field override: " + std::string(fieldName.GetStr()));
            }
            if (!WriteFieldToBytes(*field, value, blob.uniformBytes, error)) {
                return InvalidArg(std::move(error));
            }
        }

        for (const auto &[texName, texHandle] : overrides.textures) {
            const auto *slotDesc = layout.FindTexture(texName);
            if (!slotDesc) {
                return InvalidArg("Unknown material texture override: " + std::string(texName.GetStr()));
            }
            auto *binding = FindBlobTextureByBinding(blob, slotDesc->binding);
            if (!binding) {
                return InvalidArg("Material texture slot binding not present in blob");
            }
            binding->texture = texHandle;
            if (resolveBindlessTex && binding->bindlessUniformOffset != UINT32_MAX &&
                binding->bindlessUniformOffset <= blob.uniformBytes.size() &&
                blob.uniformBytes.size() - binding->bindlessUniformOffset >= sizeof(uint32_t)) {
                WriteU32LittleEndian(blob.uniformBytes, binding->bindlessUniformOffset, resolveBindlessTex(texHandle));
            }
        }

        for (const auto &[sampName, sampHandle] : overrides.samplers) {
            const auto *slotDesc = layout.FindSampler(sampName);
            if (!slotDesc) {
                return InvalidArg("Unknown material sampler override: " + std::string(sampName.GetStr()));
            }
            auto *binding = FindBlobSamplerByBinding(blob, slotDesc->binding);
            if (!binding) {
                return InvalidArg("Material sampler slot binding not present in blob");
            }
            binding->sampler = sampHandle;
            if (resolveBindlessSampler && binding->bindlessUniformOffset != UINT32_MAX &&
                binding->bindlessUniformOffset <= blob.uniformBytes.size() &&
                blob.uniformBytes.size() - binding->bindlessUniformOffset >= sizeof(uint32_t)) {
                WriteU32LittleEndian(blob.uniformBytes, binding->bindlessUniformOffset, resolveBindlessSampler(sampHandle));
            }
        }

        blob.contentHash = ComputeContentHash(blob);
        SceneSurfaceFacts facts = ExtractSurfaceFacts(layout, blob, opaqueRenderState, 1u);
        return MaterialBindOutput{std::move(blob), facts};
    }

    FrameOperationResult MaterialBinder::PatchScalarOverride(const MaterialSet2Layout &layout,
                                                             MaterialParamBlob        &blob,
                                                             Name                      fieldName,
                                                             const ShaderDataValue    &value) noexcept
    {
        if (blob.layoutFingerprint != layout.layoutFingerprint || blob.uniformBytes.size() != layout.uniformByteSize) {
            return InvalidArg("Material blob layout fingerprint or uniform size mismatch");
        }
        const auto *field = layout.FindField(fieldName);
        if (!field) {
            return InvalidArg("Unknown material field: " + std::string(fieldName.GetStr()));
        }
        std::string error;
        if (!WriteFieldToBytes(*field, value, blob.uniformBytes, error)) {
            return InvalidArg(std::move(error));
        }
        blob.contentHash = ComputeContentHash(blob);
        return FrameOperationComplete{};
    }

    FrameOperationResult MaterialBinder::PatchTextureOverride(const MaterialSet2Layout &layout,
                                                              MaterialParamBlob        &blob,
                                                              Name                      textureName,
                                                              TextureResHandle          texture,
                                                              uint32_t                  bindlessIndex) noexcept
    {
        if (blob.layoutFingerprint != layout.layoutFingerprint) {
            return InvalidArg("Material blob layout fingerprint mismatch");
        }
        const auto *slotDesc = layout.FindTexture(textureName);
        if (!slotDesc) {
            return InvalidArg("Unknown material texture slot: " + std::string(textureName.GetStr()));
        }
        auto *binding = FindBlobTextureByBinding(blob, slotDesc->binding);
        if (!binding) {
            return InvalidArg("Material texture slot binding missing from blob");
        }
        if (binding->bindlessUniformOffset != UINT32_MAX && bindlessIndex != UINT32_MAX) {
            if (binding->bindlessUniformOffset > blob.uniformBytes.size() ||
                blob.uniformBytes.size() - binding->bindlessUniformOffset < sizeof(uint32_t)) {
                return InvalidArg("Material texture bindlessUniformOffset exceeds uniform buffer size");
            }
            WriteU32LittleEndian(blob.uniformBytes, binding->bindlessUniformOffset, bindlessIndex);
        }
        binding->texture = texture;
        blob.contentHash = ComputeContentHash(blob);
        return FrameOperationComplete{};
    }

    FrameOperationResult MaterialBinder::ResetOverride(const MaterialSet2Layout &layout,
                                                       const MaterialParamBlob  &templateDefaultBlob,
                                                       MaterialParamBlob        &blob,
                                                       Name                      paramName) noexcept
    {
        if (blob.layoutFingerprint != layout.layoutFingerprint || templateDefaultBlob.layoutFingerprint != layout.layoutFingerprint ||
            blob.uniformBytes.size() != layout.uniformByteSize || templateDefaultBlob.uniformBytes.size() != layout.uniformByteSize) {
            return InvalidArg("Material blob layout fingerprint or uniform size mismatch");
        }

        if (const auto *field = layout.FindField(paramName)) {
            if (field->byteOffset > blob.uniformBytes.size() || field->byteSize > blob.uniformBytes.size() - field->byteOffset) {
                return InvalidArg("Material field range out of bounds");
            }
            std::memcpy(blob.uniformBytes.data() + field->byteOffset,
                        templateDefaultBlob.uniformBytes.data() + field->byteOffset,
                        field->byteSize);
            blob.contentHash = ComputeContentHash(blob);
            return FrameOperationComplete{};
        }

        if (const auto *texDesc = layout.FindTexture(paramName)) {
            auto       *dst = FindBlobTextureByBinding(blob, texDesc->binding);
            const auto *src = FindBlobTextureByBinding(templateDefaultBlob, texDesc->binding);
            if (!dst || !src) {
                return InvalidArg("Material texture binding missing during reset");
            }
            *dst = *src;
            if (src->bindlessUniformOffset != UINT32_MAX && src->bindlessUniformOffset <= blob.uniformBytes.size() &&
                blob.uniformBytes.size() - src->bindlessUniformOffset >= sizeof(uint32_t)) {
                std::memcpy(blob.uniformBytes.data() + src->bindlessUniformOffset,
                            templateDefaultBlob.uniformBytes.data() + src->bindlessUniformOffset,
                            sizeof(uint32_t));
            }
            blob.contentHash = ComputeContentHash(blob);
            return FrameOperationComplete{};
        }

        if (const auto *sampDesc = layout.FindSampler(paramName)) {
            auto       *dst = FindBlobSamplerByBinding(blob, sampDesc->binding);
            const auto *src = FindBlobSamplerByBinding(templateDefaultBlob, sampDesc->binding);
            if (!dst || !src) {
                return InvalidArg("Material sampler binding missing during reset");
            }
            *dst = *src;
            if (src->bindlessUniformOffset != UINT32_MAX && src->bindlessUniformOffset <= blob.uniformBytes.size() &&
                blob.uniformBytes.size() - src->bindlessUniformOffset >= sizeof(uint32_t)) {
                std::memcpy(blob.uniformBytes.data() + src->bindlessUniformOffset,
                            templateDefaultBlob.uniformBytes.data() + src->bindlessUniformOffset,
                            sizeof(uint32_t));
            }
            blob.contentHash = ComputeContentHash(blob);
            return FrameOperationComplete{};
        }

        return InvalidArg("Unknown material parameter for reset: " + std::string(paramName.GetStr()));
    }

    bool MaterialBinder::PatchBindlessTextureIndex(MaterialParamBlob &blob, TextureResHandle texture, uint32_t newBindlessIndex) noexcept
    {
        if (!texture.IsValid()) {
            return false;
        }
        bool patched = false;
        for (const auto &binding : blob.textures) {
            if (binding.texture == texture && binding.bindlessUniformOffset != UINT32_MAX &&
                binding.bindlessUniformOffset <= blob.uniformBytes.size() &&
                blob.uniformBytes.size() - binding.bindlessUniformOffset >= sizeof(uint32_t)) {
                WriteU32LittleEndian(blob.uniformBytes, binding.bindlessUniformOffset, newBindlessIndex);
                patched = true;
            }
        }
        if (patched) {
            blob.contentHash = ComputeContentHash(blob);
        }
        return patched;
    }

    SceneSurfaceFacts MaterialBinder::ExtractSurfaceFacts(const MaterialSet2Layout  &layout,
                                                          const MaterialParamBlob   &blob,
                                                          const MaterialRenderState &opaqueRenderState,
                                                          uint64_t                   revision) noexcept
    {
        SceneSurfaceFacts facts;
        facts.revision           = revision;
        facts.positionsPreserved = true;
        facts.counterClockwise   = true;
        facts.standardDepth      = opaqueRenderState.depth.test && opaqueRenderState.depth.write;

        if (opaqueRenderState.cullMode == CullModeFlagBits::NONE) {
            facts.cull = SceneSurfaceCull::NONE;
        } else if (opaqueRenderState.cullMode == CullModeFlagBits::FRONT) {
            facts.cull = SceneSurfaceCull::FRONT;
        } else {
            facts.cull = SceneSurfaceCull::BACK;
        }

        Vector4    surfaceFactors{};
        const bool hasSurfaceFactors = ReadBlobFloat4Raw(layout, blob, Name("surfaceFactors"), surfaceFactors);
        float      alphaCutoff       = 0.f;
        const bool hasAlphaCutoff    = ReadBlobFloatRaw(layout, blob, Name("alphaCutoff"), alphaCutoff);

        const bool maskedByAlphaCutoff = hasAlphaCutoff && std::isfinite(alphaCutoff) && alphaCutoff > 0.f;
        const bool maskedBySurfaceW    = hasSurfaceFactors && std::isfinite(surfaceFactors.w) && surfaceFactors.w > 0.f;
        if (opaqueRenderState.blend.blendEn) {
            facts.coverage = SceneSurfaceCoverage::TRANSPARENT;
        } else if (maskedByAlphaCutoff || maskedBySurfaceW) {
            facts.coverage = SceneSurfaceCoverage::MASKED;
        } else {
            facts.coverage = SceneSurfaceCoverage::OPAQUE;
        }

        facts.opaquePickable = facts.coverage != SceneSurfaceCoverage::TRANSPARENT && facts.standardDepth;

        Vector4        albedoRaw{};
        BlobReadStatus albedoStatus = ReadBlobFloat4Checked(layout, blob, Name("baseColorFactor"), albedoRaw);
        if (albedoStatus == BlobReadStatus::ABSENT) {
            albedoStatus = ReadBlobFloat4Checked(layout, blob, Name("tint"), albedoRaw);
        }
        if (albedoStatus == BlobReadStatus::ABSENT) {
            albedoStatus = ReadBlobFloat4Checked(layout, blob, Name("albedo"), albedoRaw);
        }

        float          metallic       = 0.f;
        BlobReadStatus metallicStatus = BlobReadStatus::ABSENT;
        Vector4        surfaceLegacy{};
        if (hasSurfaceFactors) {
            if (!std::isfinite(surfaceFactors.y)) {
                metallicStatus = BlobReadStatus::NON_FINITE;
            } else {
                metallic       = std::clamp(surfaceFactors.y, 0.f, 1.f);
                metallicStatus = BlobReadStatus::VALID;
            }
        } else if (ReadBlobFloat4Raw(layout, blob, Name("surface"), surfaceLegacy)) {
            if (!std::isfinite(surfaceLegacy.y)) {
                metallicStatus = BlobReadStatus::NON_FINITE;
            } else {
                metallic       = std::clamp(surfaceLegacy.y, 0.f, 1.f);
                metallicStatus = BlobReadStatus::VALID;
            }
        } else {
            float scalarMetallic = 0.f;
            metallicStatus       = ReadBlobFloatChecked(layout, blob, Name("metallic"), scalarMetallic);
            if (metallicStatus == BlobReadStatus::VALID) {
                metallic = std::clamp(scalarMetallic, 0.f, 1.f);
            }
        }

        Vector4        emissiveRaw{};
        BlobReadStatus emissiveStatus = ReadBlobFloat4Checked(layout, blob, Name("emissiveFactor"), emissiveRaw);
        if (emissiveStatus == BlobReadStatus::ABSENT) {
            emissiveStatus = ReadBlobFloat4Checked(layout, blob, Name("emissive"), emissiveRaw);
        }

        const bool hasNonFiniteGi = albedoStatus == BlobReadStatus::NON_FINITE || metallicStatus == BlobReadStatus::NON_FINITE ||
                                    emissiveStatus == BlobReadStatus::NON_FINITE;
        if (hasNonFiniteGi) {
            facts.giDiffuse  = Vector3{0.f, 0.f, 0.f};
            facts.giEmissive = Vector3{0.f, 0.f, 0.f};
            facts.giEligible = false;
            return facts;
        }

        if (albedoStatus == BlobReadStatus::VALID) {
            const float diffuseWeight = 1.f - metallic;
            facts.giDiffuse           = Vector3{
                std::clamp(albedoRaw.x, 0.f, 1.f) * diffuseWeight,
                std::clamp(albedoRaw.y, 0.f, 1.f) * diffuseWeight,
                std::clamp(albedoRaw.z, 0.f, 1.f) * diffuseWeight,
            };
        }

        if (emissiveStatus == BlobReadStatus::VALID) {
            facts.giEmissive = Vector3{
                std::max(emissiveRaw.x, 0.f),
                std::max(emissiveRaw.y, 0.f),
                std::max(emissiveRaw.z, 0.f),
            };
        }

        facts.giEligible = facts.opaquePickable && (albedoStatus == BlobReadStatus::VALID || emissiveStatus == BlobReadStatus::VALID);
        return facts;
    }

    uint64_t MaterialBinder::ComputeContentHash(const MaterialParamBlob &blob) noexcept
    {
        uint64_t hash = FNVOffsetBias64;
        MixU64(hash, blob.layoutFingerprint);
        MixU64(hash, static_cast<uint64_t>(blob.uniformBytes.size()));
        if (!blob.uniformBytes.empty()) {
            hash = Fnv1a64(std::span<const uint8_t>{blob.uniformBytes.data(), blob.uniformBytes.size()}, hash);
        }
        MixU64(hash, static_cast<uint64_t>(blob.textures.size()));
        for (const auto &tex : blob.textures) {
            MixU64(hash, tex.binding);
            MixU64(hash, tex.texture.index);
            MixU64(hash, tex.texture.generation);
            MixU64(hash, static_cast<uint64_t>(tex.fallback));
            MixU64(hash, tex.bindlessUniformOffset);
        }
        MixU64(hash, static_cast<uint64_t>(blob.samplers.size()));
        for (const auto &samp : blob.samplers) {
            MixU64(hash, samp.binding);
            MixU64(hash, samp.sampler.index);
            MixU64(hash, samp.sampler.generation);
            MixU64(hash, samp.bindlessUniformOffset);
        }
        return hash == 0 ? 1ull : hash;
    }

} // namespace sky::aurora
