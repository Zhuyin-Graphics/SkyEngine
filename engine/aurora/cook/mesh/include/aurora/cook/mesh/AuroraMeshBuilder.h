//
// Aurora mesh builder: AssetBuilder implementation cooking mesh sources
// (gltf/glb/fbx/obj) into an atomic Mesh/Skin/Skeleton product group.
//

#pragma once

#include <aurora/cook/mesh/AuroraMeshBuilderBase.h>

#include <string>
#include <string_view>
#include <vector>

namespace sky::aurora {

    class AuroraMeshBuilder : public AuroraMeshBuilderBase {
    public:
        AuroraMeshBuilder()           = default;
        ~AuroraMeshBuilder() override = default;

        const std::vector<std::string> &GetExtensions() const override
        {
            return extensions;
        }
        std::string_view QueryType(const std::string &) const override;

        void          Request(const AssetBuildRequest &request, AssetBuildResult &result) override;
        ProductStatus InspectProductStatistics(const AssetBuildRequest &request, std::string &output) const override;

    private:
        std::vector<std::string> extensions = {".gltf", ".glb", ".fbx", ".obj"};
    };

} // namespace sky::aurora
