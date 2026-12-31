#include <animation/assets/GraphAsset.h>

#include <animation/assets/AnimationComponentData.h>
#include <framework/asset/AssetManager.h>
#include <framework/serialization/BinaryArchive.h>
#include <framework/serialization/SerializationContext.h>

namespace sky::animation {

    namespace {
        constexpr uint32_t kGraphProductMagic = 0x33524741u; // "AGR3"
        constexpr uint32_t kMaxGraphJsonBytes = 8u * 1024u * 1024u;

        class GraphHandler final : public AssetHandler<GraphAsset> {
        public:
            bool SaveChecked(OStreamArchive &archive, const std::shared_ptr<AssetBase> &assetBase) override
            {
                if (!assetBase || assetBase->GetType() != Name(AssetTraits<GraphAsset>::ASSET_TYPE.data())) {
                    return false;
                }
                const auto  typed = std::static_pointer_cast<Asset<GraphAsset>>(assetBase);
                CookedGraph verified;
                const auto  val = CompileGraphDefinition(typed->Data().graph.definition, verified);
                if (!val) {
                    return false;
                }
                if (verified.topologicalNodes != typed->Data().graph.topologicalNodes ||
                    verified.dependencies != typed->Data().graph.dependencies) {
                    return false;
                }
                return AssetHandler<GraphAsset>::SaveChecked(archive, assetBase);
            }
        };
    } // namespace

    void GraphAssetData::Save(BinaryOutputArchive &archive) const
    {
        GraphSource src;
        src.definition = graph.definition;
        std::string json;
        if (!WriteGraphSource(src, json, false)) {
            json.clear();
        }

        archive.SaveValue(kGraphProductMagic);
        archive.SaveValue(GRAPH_VERSION);
        archive.SaveValue(static_cast<uint32_t>(json.size()));
        if (!json.empty()) {
            archive.SaveValue(json.data(), static_cast<uint32_t>(json.size()));
        }
        archive.SaveValue(static_cast<uint32_t>(graph.topologicalNodes.size()));
        for (const uint32_t idx : graph.topologicalNodes) {
            archive.SaveValue(idx);
        }
        archive.SaveValue(static_cast<uint32_t>(graph.dependencies.size()));
        for (const auto &dep : graph.dependencies) {
            archive.SaveValue(dep.ToString());
        }
    }

    void GraphAssetData::Load(BinaryInputArchive &archive)
    {
        uint32_t magic = 0;
        uint32_t ver   = 0;
        archive.LoadValue(magic);
        archive.LoadValue(ver);
        if (!archive.IsValid() || magic != kGraphProductMagic || ver != GRAPH_VERSION) {
            archive.Invalidate();
            return;
        }

        std::string json;
        if (!archive.LoadStringBounded(json, kMaxGraphJsonBytes) || json.empty()) {
            archive.Invalidate();
            return;
        }

        uint32_t topoCount = 0;
        if (!archive.LoadCheckedCount(topoCount, 4096u, sizeof(uint32_t))) {
            archive.Invalidate();
            return;
        }
        std::vector<uint32_t> savedTopo(topoCount);
        for (uint32_t &idx : savedTopo) {
            archive.LoadValue(idx);
        }

        uint32_t depCount = 0;
        if (!archive.LoadCheckedCount(depCount, 4096u, sizeof(uint32_t) + 1u)) {
            archive.Invalidate();
            return;
        }
        std::vector<Uuid> savedDeps(depCount);
        for (auto &dep : savedDeps) {
            std::string str;
            if (!archive.LoadStringBounded(str, 64u) || str.empty()) {
                archive.Invalidate();
                return;
            }
            dep = Uuid::CreateFromString(str);
        }
        if (!archive.IsValid()) {
            archive.Invalidate();
            return;
        }

        GraphSource parsed;
        if (const auto parseVal = ParseGraphSource(json, parsed); !parseVal) {
            archive.Invalidate();
            return;
        }
        GraphAssetData candidate;
        candidate.validation = CompileGraphDefinition(parsed.definition, candidate.graph);
        if (!candidate.validation) {
            archive.Invalidate();
            return;
        }
        if (candidate.graph.topologicalNodes != savedTopo || candidate.graph.dependencies != savedDeps) {
            archive.Invalidate();
            return;
        }
        *this = std::move(candidate);
    }

    void RegisterGraphAssets(SerializationContext *context)
    {
        RegisterAnimationComponentData(context);
        context->Register<GraphAssetData>("GraphAssetData")
            .BinLoad<&GraphAssetData::Load>()
            .BinSave<&GraphAssetData::Save>();
        AssetManager::Get()->RegisterAssetHandler(AssetTraits<GraphAsset>::ASSET_TYPE, new GraphHandler());
    }

} // namespace sky::animation
