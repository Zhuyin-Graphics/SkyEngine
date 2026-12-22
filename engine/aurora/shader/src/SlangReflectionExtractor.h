//
// Slang reflection extraction: resources, uniform blocks, vertex inputs, and MSL SubpassInput compatibility.
//

#pragma once

#include <aurora/rhi/ShaderArtifact.h>
#include <aurora/rhi/ShaderReflection.h>
#include <slang.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace sky::aurora {

    SlangStage         ToSlangStage(ShaderStageFlagBit stage);
    SlangCompileTarget ToSlangTarget(ShaderTarget target);
    const char        *SlangTargetProfile(ShaderTarget target);
    ShaderScalarType   MapSlangScalarType(slang::TypeReflection::ScalarType type);

    bool ReflectSlangVertexInput(slang::VariableLayoutReflection *variable, uint32_t parentLocation, ShaderReflection &reflection);

    bool CollectSlangResources(slang::ProgramLayout    *layout,
                               ShaderReflection        &reflection,
                               ShaderTarget             target,
                               ShaderStageFlagBit       stage,
                               slang::IMetadata        *metadata,
                               std::string             &error,
                               bool                     includeEntryScope = false,
                               std::string_view         mslSource         = {},
                               std::string_view         mslEntryName      = {},
                               bool                     requireAttributes = true,
                               std::span<const uint8_t> targetCode        = {});

    uint64_t ComputeMaterialGroup2Fingerprint(const ShaderReflection &reflection);

} // namespace sky::aurora
