//
// GlobalVariantLayout: the global pipeline variant layout, shared across all
// shaders. Pipeline keys use the shared definition and reserved bit region.
//

#pragma once

#include <aurora/rhi/VertexSemantic.h>
#include <aurora/shader/ShaderVariant.h>

#include <cstdint>
#include <string>

namespace sky {
    class IFileSystem;
}
namespace sky::aurora {

    class ShaderFileSystem;
    struct DeviceCapability;

    class GlobalVariantLayout {
    public:
        uint16_t reservedBits = 0;

        // Fingerprint of the pipeline region definition; invalidates cached shaders when layout changes.
        uint64_t fingerprint = 0;

        ShaderVariantSchema schema;

        uint16_t PipelineRegionBits() const
        {
            return reservedBits;
        }
        uint16_t VertexRegionBase() const
        {
            return reservedBits;
        }
        uint16_t ShaderRegionBase() const
        {
            return static_cast<uint16_t>(reservedBits + kVertexSemanticBits);
        }

        bool Init(std::string *error = nullptr);

        bool Load(ShaderFileSystem &fs, const std::string &path, std::string *error = nullptr);
        bool LoadPublished(sky::IFileSystem &products, std::string *error = nullptr);

        const ShaderVariantSchema::Entry *Find(Name key) const;

        std::string ToString(const ShaderVariantKey &key) const;
        std::string ToString(const ShaderVariantKey &key, const ShaderVariantSchema &perShaderSchema) const;
    };

    void AppendTileLocalReadVariants(const DeviceCapability &caps, const GlobalVariantLayout &layout, ShaderVariant &pipelineValues);

} // namespace sky::aurora
