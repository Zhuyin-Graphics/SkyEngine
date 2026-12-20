#include <content/world/WorldAssetLoader.h>

#include <content/assets/WorldAsset.h>
#include <framework/asset/AssetManager.h>

namespace sky::content {
    namespace {
        class WorldAssetLoader final : public IWorldAssetLoader {
        public:
            bool Load(std::string_view path, WorldPtr &out, std::string &error) const override
            {
                error.clear();
                if (path.empty()) {
                    error = "World product path is empty";
                    return false;
                }
                AssetLoadError loadError = AssetLoadError::None;
                const auto     productId = AssetManager::Get()->ResolveAssetPath(path, AssetLoadPolicy::ProductsOnly);
                if (!productId) {
                    error = "World product path is missing or ambiguous: " + std::string(path);
                    return false;
                }
                const auto rawProduct = AssetManager::Get()->LoadAsset(productId, AssetLoadPolicy::ProductsOnly, &loadError);
                if (!rawProduct) {
                    error = "World product failed to open (" + std::string(AssetLoadErrorToString(loadError)) + "): " + std::string(path);
                    return false;
                }
                if (rawProduct->GetType() != Name(std::string(AssetTraits<World>::ASSET_TYPE).c_str())) {
                    error = "World product has wrong asset type: " + std::string(path);
                    return false;
                }
                const auto product = std::static_pointer_cast<Asset<World>>(rawProduct);
                product->BlockUntilLoaded();
                if (!product->IsLoaded()) {
                    error = "World product failed to decode (" + std::string(AssetLoadErrorToString(product->GetLoadError())) + "): " +
                            std::string(path);
                    return false;
                }
                if (!product->Data().IsLoadValid()) {
                    error = "World product is invalid: " + product->Data().GetLoadError();
                    return false;
                }
                return InstantiateWorldAsset(product->Data(), out, error);
            }
        };
    } // namespace

    std::unique_ptr<IWorldAssetLoader> CreateWorldAssetLoader()
    {
        return std::make_unique<WorldAssetLoader>();
    }
} // namespace sky::content
