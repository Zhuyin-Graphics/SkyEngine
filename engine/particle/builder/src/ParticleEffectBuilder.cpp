#include <particle/builder/ParticleEffectBuilder.h>

#include <content/assets/CurveAsset.h>
#include <content/assets/CurveSource.h>
#include <core/file/FileUtil.h>
#include <core/hash/Fnv1a.h>
#include <framework/asset/AssetBuilder.h>
#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetManager.h>
#include <particle/ParticleCompiler.h>
#include <particle/assets/ParticleEffectAsset.h>
#include <particle/assets/ParticleReflectJson.h>

#include <algorithm>
#include <fstream>
#include <string_view>

namespace sky::particle {
    namespace {
        bool ResolveCurveAssetForCook(const Uuid &assetId, curve::Curve &outCurve, std::string &error)
        {
            if (auto *db = AssetDataBase::Get()) {
                std::string path;
                if (db->GetAbsoluteSourcePath(assetId, path)) {
                    std::ifstream stream(PathFromUtf8(path), std::ios::binary | std::ios::ate);
                    if (!stream) {
                        error = "Cannot open referenced curve source: " + path;
                        return false;
                    }
                    const auto size = stream.tellg();
                    if (size <= 0 || static_cast<uint64_t>(size) > curve::MAX_CURVE_SOURCE_BYTES) {
                        error = "Referenced curve source size is invalid: " + path;
                        return false;
                    }
                    std::string curveText(static_cast<size_t>(size), '\0');
                    stream.seekg(0);
                    if (!stream.read(curveText.data(), static_cast<std::streamsize>(size))) {
                        error = "Cannot read complete curve source: " + path;
                        return false;
                    }
                    return curve::ParseCurveSource(curveText, outCurve, error);
                }
            }
            if (auto *am = AssetManager::Get()) {
                if (auto asset = am->FindAsset(assetId); asset && asset->IsLoaded() && asset->GetType() == Name("Curve")) {
                    outCurve = std::static_pointer_cast<Asset<curve::CurveAsset>>(asset)->Data().curve;
                    return outCurve.Validate(error);
                }
            }
            error = "Referenced curve asset not found: " + assetId.ToString();
            return false;
        }
    } // namespace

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
            std::vector<Uuid> bakedCurves;
            if (!ResolveParticleCurveAssets(desc, ResolveCurveAssetForCook, bakedCurves, error)) {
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
