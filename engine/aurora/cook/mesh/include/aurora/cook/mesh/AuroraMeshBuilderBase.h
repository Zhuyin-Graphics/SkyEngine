//
// Shared AssetBuilder base for Aurora mesh builders sharing the "mesh" cook-settings domain.
//

#pragma once

#include <aurora/cook/mesh/MeshBuildConfig.h>
#include <core/type/TypeInfo.h>
#include <framework/asset/AssetBuilder.h>

#include <string>
#include <string_view>

namespace sky::aurora {

    class AuroraMeshBuilderBase : public AssetBuilder {
    public:
        std::string_view GetSettingsDomain() const override
        {
            return "mesh";
        }

        const TypeInfoRT *GetSettingsType() const override
        {
            return TypeInfoObj<cook::MeshBuildConfig>::Get()->RtInfo();
        }

        bool ValidateSettings(const Any &settings, std::string &error) const override
        {
            const auto *cfg = settings.GetAsConst<cook::MeshBuildConfig>();
            if (cfg == nullptr) {
                error = "Mesh cook settings type mismatch";
                return false;
            }
            return cook::ValidateMeshCookSettings(*cfg, error);
        }
    };

} // namespace sky::aurora
