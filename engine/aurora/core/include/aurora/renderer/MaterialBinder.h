#pragma once

#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/renderer/RenderRasterData.h>
#include <aurora/renderer/RenderResourceHandles.h>
#include <aurora/resource/MaterialSchema.h>
#include <core/name/Name.h>

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace sky::aurora {

    struct MaterialOverrideInput {
        std::vector<std::pair<Name, ShaderDataValue>>  fields;
        std::vector<std::pair<Name, TextureResHandle>> textures;
        std::vector<std::pair<Name, SamplerHandle>>    samplers;
        std::vector<std::string>                       optionOverrides;
    };

    struct MaterialBindOutput {
        MaterialParamBlob blob;
        SceneSurfaceFacts surfaceFacts;
    };

    // Pure-CPU Set-2 material parameter packer and surface-fact extractor (zero Framework dependency).
    class MaterialBinder final {
    public:
        static std::variant<FrameError, MaterialParamBlob>
        PackDefaultBlob(const MaterialSet2Layout                       &layout,
                        const MaterialOverrideInput                    &defaults               = {},
                        const std::function<uint32_t(TextureResHandle)> &resolveBindlessTex    = {},
                        const std::function<uint32_t(SamplerHandle)>   &resolveBindlessSampler = {}) noexcept;

        static std::variant<FrameError, MaterialBindOutput>
        PackInstance(const MaterialSchema                           &schema,
                     const MaterialParamBlob                        &templateDefaultBlob,
                     const MaterialOverrideInput                    &overrides,
                     const MaterialRenderState                      &opaqueRenderState      = {},
                     const std::function<uint32_t(TextureResHandle)> &resolveBindlessTex    = {},
                     const std::function<uint32_t(SamplerHandle)>   &resolveBindlessSampler = {}) noexcept;

        static FrameOperationResult PatchScalarOverride(const MaterialSet2Layout &layout,
                                                        MaterialParamBlob        &blob,
                                                        Name                      fieldName,
                                                        const ShaderDataValue    &value) noexcept;

        static FrameOperationResult PatchTextureOverride(const MaterialSet2Layout &layout,
                                                         MaterialParamBlob        &blob,
                                                         Name                      textureName,
                                                         TextureResHandle          texture,
                                                         uint32_t                  bindlessIndex = UINT32_MAX) noexcept;

        static FrameOperationResult ResetOverride(const MaterialSet2Layout &layout,
                                                  const MaterialParamBlob  &templateDefaultBlob,
                                                  MaterialParamBlob        &blob,
                                                  Name                      paramName) noexcept;

        static bool PatchBindlessTextureIndex(MaterialParamBlob &blob, TextureResHandle texture, uint32_t newBindlessIndex) noexcept;

        static SceneSurfaceFacts ExtractSurfaceFacts(const MaterialSet2Layout  &layout,
                                                     const MaterialParamBlob   &blob,
                                                     const MaterialRenderState &opaqueRenderState,
                                                     uint64_t                   revision = 1) noexcept;

        static uint64_t ComputeContentHash(const MaterialParamBlob &blob) noexcept;
    };

} // namespace sky::aurora
