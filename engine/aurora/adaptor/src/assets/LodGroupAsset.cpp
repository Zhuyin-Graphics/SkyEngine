//
// LodGroupAssetData Bin save/load (versioned ordered levels of screenSize + mesh Uuid).
//

#include <aurora/adaptor/assets/LodGroupAsset.h>

#include <core/logger/Logger.h>

#include <cmath>
#include <string>

static const char *TAG = "AuroraLodGroupAsset";

namespace sky::aurora {

    namespace {
        constexpr uint32_t MAX_LOD_LEVELS      = 64;
        constexpr uint64_t MIN_LOD_LEVEL_BYTES = sizeof(float) + sizeof(uint32_t);
    } // namespace

    void LodGroupAssetData::Save(BinaryOutputArchive &ar) const
    {
        if (version != CURRENT_VERSION || levels.size() > MAX_LOD_LEVELS) {
            ar.Invalidate();
            return;
        }
        ar.SaveValue(version);
        ar.SaveValue(static_cast<uint32_t>(levels.size()));
        for (const auto &level : levels) {
            ar.SaveValue(level.screenSize);
            ar.SaveValue(level.mesh.ToString());
        }
    }

    void LodGroupAssetData::Load(BinaryInputArchive &ar)
    {
        LodGroupAssetData candidate;
        ar.LoadValue(candidate.version);
        if (!ar.IsValid() || candidate.version != CURRENT_VERSION) {
            LOG_E(TAG, "unsupported lod group asset version: %u (expected %u)", candidate.version, CURRENT_VERSION);
            ar.Invalidate();
            return;
        }

        uint32_t count = 0;
        if (!ar.LoadCheckedCount(count, MAX_LOD_LEVELS, MIN_LOD_LEVEL_BYTES)) {
            return;
        }
        candidate.levels.resize(count);
        for (auto &level : candidate.levels) {
            ar.LoadValue(level.screenSize);
            if (!ar.IsValid() || !std::isfinite(level.screenSize)) {
                ar.Invalidate();
                return;
            }
            std::string meshStr;
            if (!ar.LoadStringBounded(meshStr, 256)) {
                return;
            }
            level.mesh = Uuid::CreateFromString(meshStr);
        }
        *this = std::move(candidate);
    }

    void LodGroupAssetData::clear()
    {
        levels.clear();
    }

} // namespace sky::aurora
