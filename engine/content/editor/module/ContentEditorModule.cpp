#include <content/assets/CurveAsset.h>
#include <content/assets/CurveSource.h>
#include <content/editor/CurveEditor.h>
#include <content/editor/LayeredSceneDocument.h>
#include <content/editor/WorldEditorUi.h>
#include <editor/core/asset/EditorAssetCatalog.h>
#include <editor/core/asset/EditorCurvePreview.h>
#include <editor/core/document/SceneDocumentBackendRegistry.h>
#include <editor/core/document/SourceDocumentStorage.h>
#include <editor/ui/AssetViewProvider.h>
#include <editor/widgets/IWorldEditorUi.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetManager.h>
#include <framework/interface/IModule.h>
#include <framework/interface/Interface.h>

#include <mutex>
#include <unordered_map>

namespace sky::content::editor {
    namespace {
        struct CurvePreviewCache {
            std::mutex                              mutex;
            uint64_t                                revision = ~0ULL;
            std::unordered_map<Uuid, curve::Curve>  entries;
        };

        sky::editor::EditorCurvePreviewProvider MakeCurvePreviewProvider(std::shared_ptr<CurvePreviewCache> cache)
        {
            return [cache = std::move(cache)](const Uuid &assetId, curve::Curve &outCurve) -> bool {
                if (!assetId) {
                    return false;
                }
                if (auto *am = AssetManager::Get()) {
                    if (auto asset = am->FindAsset(assetId); asset && asset->IsLoaded() && asset->GetType() == Name("Curve")) {
                        outCurve = std::static_pointer_cast<Asset<curve::CurveAsset>>(asset)->Data().curve;
                        return !outCurve.keys.empty();
                    }
                }
                auto *db = AssetDataBase::Get();
                if (!db) {
                    return false;
                }
                const auto source = db->FindAsset(assetId);
                if (!source || source->ext != ".curve") {
                    return false;
                }
                const uint64_t rev = sky::editor::EditorAssetCatalog::Get()->GetStateRevision();
                {
                    std::lock_guard<std::mutex> lock(cache->mutex);
                    if (cache->revision != rev) {
                        cache->entries.clear();
                        cache->revision = rev;
                    } else if (const auto it = cache->entries.find(assetId); it != cache->entries.end()) {
                        outCurve = it->second;
                        return !outCurve.keys.empty();
                    }
                }
                std::string text;
                std::string error;
                auto        storage = sky::editor::MakeAssetSourceStorage(assetId, curve::MAX_CURVE_SOURCE_BYTES);
                if (!storage.read || !storage.read(text)) {
                    return false;
                }
                curve::Curve parsed;
                if (!curve::ParseCurveSource(text, parsed, error) || parsed.keys.empty()) {
                    return false;
                }
                {
                    std::lock_guard<std::mutex> lock(cache->mutex);
                    if (cache->entries.size() >= 128u) {
                        cache->entries.clear();
                    }
                    cache->entries[assetId] = parsed;
                }
                outCurve = std::move(parsed);
                return true;
            };
        }
    } // namespace

    class ContentEditorModule final : public IModule {
    public:
        bool Init(const StartArguments &) override
        {
            if (provider || worldUi || sky::editor::AssetViewProviderRegistry::Get()->Find("Curve") ||
                Interface<sky::editor::IWorldEditorUi>::Get()->GetApi()) {
                return false;
            }
            auto nextProvider = sky::curve::editor::CreateCurveViewProvider();
            auto nextWorldUi  = sky::editor::CreateWorldEditorUi();
            if (!nextProvider || !nextWorldUi) {
                return false;
            }
            auto      *sceneRegistry = sky::editor::SceneDocumentBackendRegistry::Get();
            const auto factory       = [](const auto &context) { return std::make_shared<sky::editor::LayeredSceneDocument>(context); };
            registeredWorld          = sceneRegistry->Register(".world", "Content.Editor", factory, sky::editor::LayeredSceneDocument::Prepare);
            if (!registeredWorld) {
                return false;
            }
            provider          = std::move(nextProvider);
            worldUi           = std::move(nextWorldUi);
            curvePreviewCache = std::make_shared<CurvePreviewCache>();
            sky::editor::AssetViewProviderRegistry::Get()->Register("Curve", provider.get());
            sky::editor::SetEditorCurvePreviewProvider(MakeCurvePreviewProvider(curvePreviewCache));
            Interface<sky::editor::IWorldEditorUi>::Get()->Register(*worldUi);
            return true;
        }
        void Shutdown() override
        {
            if (registeredWorld) {
                sky::editor::SceneDocumentBackendRegistry::Get()->Unregister(".world", "Content.Editor");
                registeredWorld = false;
            }
            if (!provider) {
                return;
            }
            sky::editor::SetEditorCurvePreviewProvider({});
            curvePreviewCache.reset();
            sky::editor::AssetViewProviderRegistry::Get()->Unregister("Curve", provider.get());
            if (Interface<sky::editor::IWorldEditorUi>::Get()->GetApi() == worldUi.get()) {
                Interface<sky::editor::IWorldEditorUi>::Get()->UnRegister();
            }
            worldUi.reset();
            provider.reset();
        }

    private:
        bool                                             registeredWorld = false;
        std::shared_ptr<CurvePreviewCache>               curvePreviewCache;
        std::unique_ptr<sky::editor::IAssetViewProvider> provider;
        std::unique_ptr<sky::editor::IWorldEditorUi>     worldUi;
    };
} // namespace sky::content::editor
REGISTER_MODULE_TAGGED(sky::content::editor::ContentEditorModule)
