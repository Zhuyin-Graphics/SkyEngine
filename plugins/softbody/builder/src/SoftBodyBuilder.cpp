#include <softbody/builder/SoftBodyBuilder.h>

#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/CookConfig.h>
#include <framework/asset/SourceSnapshot.h>
#include <softbody/assets/SoftBodyAsset.h>
#include <softbody/assets/SoftBodyRecipe.h>

#include <algorithm>
#include <map>

namespace sky::softbody {
    bool SoftBodyBuilder::AppendExtraCookKeyBytes(const CookConfig     &config,
                                                  const std::string    &target,
                                                  const Any            &resolvedSettings,
                                                  std::vector<uint8_t> &out) const
    {
        (void)resolvedSettings;
        if (target.empty() || config.Empty() || config.FindTarget(target) == nullptr) {
            return false;
        }
        std::string mergedMeshJson;
        std::string err;
        if (!config.ResolveMergedDomainJson(target, "mesh", mergedMeshJson, &err)) {
            return false;
        }
        const auto appendText = [&out](std::string_view text) {
            out.reserve(out.size() + text.size());
            for (const char ch : text) {
                out.push_back(static_cast<uint8_t>(ch));
            }
        };
        appendText("mesh:");
        appendText(mergedMeshJson);
        return true;
    }

    std::string_view SoftBodyBuilder::QueryType(const std::string &extension) const
    {
        return extension == ".softbodyrig" ? SOFT_BODY_ASSET_TYPE : std::string_view{};
    }

    ProductStatus SoftBodyBuilder::GatherBuildInputs(const SourceReadView &view, BuildInputManifest &out) const
    {
        const auto  file = view.primaryFile ? view.primaryFile : (view.filesystem ? view.filesystem->OpenFile(view.logicalPath) : FilePtr{});
        std::string text;
        if (!file || !file->ReadString(text)) {
            return {};
        }
        SoftBodyRecipe recipe;
        if (!ParseSoftBodyRecipe(text, recipe) || !recipe.source || recipe.source == view.uuid) {
            return {};
        }
        out.upstreamSources.push_back(recipe.source);
        return {};
    }

    void SoftBodyBuilder::Request(const AssetBuildRequest &request, AssetBuildResult &result)
    {
        result.retCode = AssetBuildRetCode::FAILED;
        result.error.clear();
        if (!request.file || !request.assetInfo) {
            result.error = "Softbody recipe source or identity is unavailable";
            return;
        }
        std::string text;
        if (!request.file->ReadString(text)) {
            result.error = "Softbody recipe read failed";
            return;
        }
        if (text.empty() || text.size() > 1024u * 1024u) {
            result.error = "Softbody recipe exceeds its size limit";
            return;
        }
        SoftBodyRecipe recipe;
        if (const auto status = ParseSoftBodyRecipe(text, recipe); !status) {
            result.error = status.message;
            return;
        }
        if (recipe.source == request.assetInfo->uuid) {
            result.error = "A softbody recipe cannot import itself";
            return;
        }
        const auto compiler = phy::MeshAuthoringCompilerRegistry::Get()->Acquire();
        if (!compiler) {
            result.error = "Mesh authoring compiler service is unavailable";
            return;
        }
        auto                *database = AssetDataBase::Get();
        const auto           original = database ? database->FindAsset(recipe.source) : AssetSourcePtr{};
        const auto           file     = OpenUpstreamSource(request, recipe.source);
        std::vector<uint8_t> bytes;
        if (!file || !file->ReadBin(bytes)) {
            result.error = "Original mesh source cannot be read";
            return;
        }
        std::string sourceExt = original ? original->ext : std::string{};
        if (sourceExt.empty() && request.snapshot) {
            for (const auto &[id, snapFile] : request.snapshot->upstreamSources) {
                if (id == recipe.source) {
                    sourceExt = snapFile.mountRelativePath.Extension();
                    break;
                }
            }
        }
        if (!database || sourceExt.empty()) {
            result.error = "Original mesh source cannot be read";
            return;
        }
        std::vector<phy::AuthoringMeshSource> sources;
        if (const auto status = compiler->Load(bytes, sourceExt, sources); !status) {
            result.error = status.message;
            return;
        }
        const auto source = std::find_if(sources.begin(), sources.end(), [&](const auto &entry) { return entry.key == recipe.sourceKey; });
        if (source == sources.end()) {
            result.error = "Recipe mesh source key no longer exists";
            return;
        }
        RigGenerationInput input;
        input.source        = *source;
        input.bodyPrimitive = recipe.settings.bodyPrimitive;
        input.controls      = recipe.controls;
        input.attachments   = recipe.settings.attachments;
        input.settings      = recipe.settings.generator;
        RigGenerationOutput rig;
        if (const auto status = GenerateRig(input, rig); !status) {
            result.error = status.message;
            return;
        }
        uint32_t slotCount = 0;
        for (const auto &primitive : source->primitives) {
            if (primitive.materialIndex >= 8192) {
                result.error = "Mesh material slot exceeds the product limit";
                return;
            }
            slotCount = std::max(slotCount, primitive.materialIndex + 1);
        }
        const auto &target = request.target;
        if (const auto status = compiler->ResolveMaterials(target, slotCount, recipe.settings.materialSlots, rig.binding.materialSlots);
            !status) {
            result.error = status.message;
            return;
        }
        if (std::find(rig.binding.materialSlots.begin(), rig.binding.materialSlots.end(), request.assetInfo->uuid) !=
            rig.binding.materialSlots.end()) {
            result.error = "A softbody recipe cannot use itself as a material";
            return;
        }
        SoftBodyAssetData body;
        body.normalPolicy = recipe.settings.normalPolicy;
        if (const auto status = ConfigureRigPhysics(recipe.settings.material, rig.mesh, body.body); !status) {
            result.error = status.message;
            return;
        }
        const std::vector<GeneratedAssetDescriptor> descriptors{{"mesh", "AuroraMesh"}, {"skin", "AuroraSkin"}, {"skeleton", "AuroraSkeleton"}};
        const std::map<std::string, std::string>    defaults{{"mesh", "mesh"}, {"skin", "skin"}, {"skeleton", "skeleton"}, {"softbody", "$source"}};
        GeneratedAssetManifest                      manifest;
        if (const auto status = database->UpdateGeneratedProducts(request.assetInfo->uuid, descriptors, defaults, manifest, request.publication);
            !status) {
            result.error = status.Describe();
            return;
        }
        phy::AuthoringProductIds ids;
        ids.sourceOwner = request.assetInfo->uuid;
        for (const auto &record : manifest.records) {
            if (!record.active) {
                continue;
            }
            if (record.key == "mesh") {
                ids.mesh = record.uuid;
            } else if (record.key == "skin") {
                ids.skin = record.uuid;
            } else if (record.key == "skeleton") {
                ids.skeleton = record.uuid;
            }
        }
        phy::AuthoringMeshProducts compiled;
        if (const auto status = compiler->Compile(*source, rig.binding, ids, compiled); !status) {
            result.error = status.message;
            return;
        }
        body.mesh           = ids.mesh;
        body.skin           = ids.skin;
        body.skeleton       = ids.skeleton;
        body.skeletonLayout = compiled.skeletonLayout;
        body.controlIds     = std::move(rig.controlIds);
        if (const auto status = ValidateSoftBodyAsset(body); !status) {
            result.error = status.message;
            return;
        }
        auto      *manager = AssetManager::Get();
        const auto product = manager->CreateBuildAsset(request.assetInfo->uuid, Name(SOFT_BODY_ASSET_TYPE.data()));
        if (!product) {
            result.error = "Softbody product handler is unavailable";
            return;
        }
        const auto asset = std::static_pointer_cast<Asset<SoftBodyAsset>>(product);
        asset->Data()    = std::move(body);
        asset->AddDependencies(ids.mesh);
        asset->AddDependencies(ids.skin);
        asset->AddDependencies(ids.skeleton);
        compiled.products.push_back(product);
        if (const auto status = manager->SaveProducts(compiled.products, target, request.publication); !status) {
            result.error = status.Describe() + "; complete recipe recook required";
            return;
        }
        std::vector<Uuid> dependencies{recipe.source};
        for (const auto &material : compiled.effectiveDependencies)
            if (std::find(dependencies.begin(), dependencies.end(), material) == dependencies.end())
                dependencies.push_back(material);
        request.assetInfo->dependencies = std::move(dependencies);
        result.retCode                  = AssetBuildRetCode::SUCCESS;
    }
} // namespace sky::softbody
