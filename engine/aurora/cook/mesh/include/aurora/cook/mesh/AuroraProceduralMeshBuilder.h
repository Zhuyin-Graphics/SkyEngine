//
// Aurora procedural mesh builder: cooks declarative .skymesh JSON recipes
// directly into AuroraMesh products without external DCC/Assimp round-trips.
//

#pragma once

#include <aurora/cook/mesh/AuroraMeshBuilderBase.h>

#include <string>
#include <string_view>
#include <vector>

namespace sky::aurora {

    class AuroraProceduralMeshBuilder : public AuroraMeshBuilderBase {
    public:
        AuroraProceduralMeshBuilder()           = default;
        ~AuroraProceduralMeshBuilder() override = default;

        const std::vector<std::string> &GetExtensions() const override
        {
            return extensions;
        }
        uint32_t GetVersion() const override
        {
            return 1;
        }
        bool IsPlatformDependent() const override
        {
            return false;
        }
        std::string_view QueryType(const std::string &) const override;

        void Request(const AssetBuildRequest &request, AssetBuildResult &result) override;

    private:
        std::vector<std::string> extensions = {".skymesh"};
    };

} // namespace sky::aurora
