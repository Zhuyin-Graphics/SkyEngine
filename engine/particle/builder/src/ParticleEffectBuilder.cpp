#include <particle/builder/ParticleEffectBuilder.h>

#include <content/assets/CurveAsset.h>
#include <content/assets/CurveSource.h>
#include <core/hash/Fnv1a.h>
#include <framework/asset/AssetBuilder.h>
#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetManager.h>
#include <particle/ParticleCompiler.h>
#include <particle/assets/ParticleEffectAsset.h>
#include <particle/assets/ParticleReflectJson.h>

#include <algorithm>
#include <string_view>

namespace sky::particle {
    class ParticleEffectBuilder final : public AssetBuilder {
    public:
        const std::vector<std::string> &GetExtensions() const override
        {
            static const std::vector<std::string> extensions{".particle"};
            return extensions;
        }
        std::string_view QueryType(const std::string &) const override
        {
            return AssetTraits<ParticleEffectAsset>::ASSET_TYPE;
        }
        ProductStatus GatherBuildInputs(const SourceReadView &view, BuildInputManifest &out) const override
        {
            const auto  file = view.primaryFile ? view.primaryFile : (view.filesystem ? view.filesystem->OpenFile(view.logicalPath) : FilePtr{});
            std::string text;
            if (!file || !file->ReadString(text)) {
                return {};
            }
            ParticleSystemDesc desc;
            std::string        error;
            if (!ParseParticleSystemJson(text, desc, error)) {
                return {};
            }
            std::vector<Uuid> curveIds;
            CollectParticleCurveAssetReferences(desc, curveIds);
            for (const auto &id : curveIds) {
                if (id && id != view.uuid && std::find(out.upstreamSources.begin(), out.upstreamSources.end(), id) == out.upstreamSources.end()) {
                    out.upstreamSources.push_back(id);
                }
            }
            return {};
        }
        void Request(const AssetBuildRequest &request, AssetBuildResult &result) override
        {
            std::string text;
            if (!request.file || !request.file->ReadString(text)) {
                result.error = "Particle source cannot be read";
                return;
            }
            ParticleSystemDesc desc;
            std::string        error;
            if (!ParseParticleSystemJson(text, desc, error)) {
                result.error = std::move(error);
                return;
            }
            const auto resolveCurve = [this, &request](const Uuid &assetId, curve::Curve &outCurve, std::string &resolveError) -> bool {
                if (const auto curveFile = OpenUpstreamSource(request, assetId)) {
                    uint64_t fileSize = 0;
                    if (curveFile->GetSize(fileSize) && (fileSize == 0 || fileSize > curve::MAX_CURVE_SOURCE_BYTES)) {
                        resolveError = "Referenced curve source size is invalid: " + assetId.ToString();
                        return false;
                    }
                    std::string curveText;
                    if (!curveFile->ReadString(curveText)) {
                        resolveError = "Cannot read referenced curve source: " + assetId.ToString();
                        return false;
                    }
                    if (curveText.empty() || curveText.size() > curve::MAX_CURVE_SOURCE_BYTES) {
                        resolveError = "Referenced curve source size is invalid: " + assetId.ToString();
                        return false;
                    }
                    return curve::ParseCurveSource(curveText, outCurve, resolveError);
                }
                if (auto *am = AssetManager::Get()) {
                    if (const auto asset = am->FindAsset(assetId); asset && asset->IsLoaded() && asset->GetType() == Name("Curve")) {
                        outCurve = std::static_pointer_cast<Asset<curve::CurveAsset>>(asset)->Data().curve;
                        return outCurve.Validate(resolveError);
                    }
                }
                resolveError = "Referenced curve asset not found: " + assetId.ToString();
                return false;
            };
            std::vector<Uuid> bakedCurves;
            if (!ResolveParticleCurveAssets(desc, resolveCurve, bakedCurves, error)) {
                result.error = std::move(error);
                return;
            }
            const auto compiled = CompileParticleSystem(desc);
            if (!compiled.succeeded) {
                result.error = compiled.diagnostics.empty() ? "Particle compilation failed" : compiled.diagnostics.front().message;
                return;
            }
            const auto asset = CreateProduct<ParticleEffectAsset>(request, result);
            if (!asset)
                return;
            asset->Data().sourceHash = Fnv1a64(text);
            asset->Data().system     = compiled.system;
            asset->Data().valid      = true;

            // Curves are baked into LUTs at cook time; only runtime renderer resources become product dependencies.
            for (const auto &emitter : compiled.system.emitters) {
                for (const auto &renderer : emitter.renderers) {
                    AddRuntimeDependency(asset, renderer.texture);
                    AddRuntimeDependency(asset, renderer.mesh);
                }
            }
            FinishProduct(asset, request, result);
        }
    };

    void RegisterParticleBuilder()
    {
        AssetBuilderManager::Get()->RegisterBuilder(new ParticleEffectBuilder());
    }
} // namespace sky::particle
