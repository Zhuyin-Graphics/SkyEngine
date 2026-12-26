#pragma once

#include <aurora/cook/mesh/AuroraMeshBuilderBase.h>

namespace sky::aurora {

    // Cooks declarative `.skinrig` JSON recipes into AuroraMesh + AuroraSkin (+ optional AuroraSkeleton)
    // using Animation.Authoring.Static's AutoSkinning kernel and Aurora's MeshAssembler.
    class AuroraSkinRigBuilder final : public AuroraMeshBuilderBase {
    public:
        AuroraSkinRigBuilder()           = default;
        ~AuroraSkinRigBuilder() override = default;

        const std::vector<std::string> &GetExtensions() const override
        {
            static const std::vector<std::string> kExts = {".skinrig"};
            return kExts;
        }
        std::string_view QueryType(const std::string &ext) const override;

        ProductStatus GatherBuildInputs(const SourceReadView &view, BuildInputManifest &out) const override;
        void          Request(const AssetBuildRequest &request, AssetBuildResult &result) override;
    };

} // namespace sky::aurora
