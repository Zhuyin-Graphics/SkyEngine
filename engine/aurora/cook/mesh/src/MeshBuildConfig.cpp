//
// Mesh cook configuration reflection, validation, and material resolution (see MeshBuildConfig.h).
//

#include <aurora/cook/mesh/MeshBuildConfig.h>

#include <aurora/adaptor/assets/MeshAsset.h>
#include <aurora/adaptor/assets/SceneAssets.h>
#include <aurora/cook/mesh/MeshProcess.h>
#include <aurora/cook/mesh/MeshSource.h>
#include <aurora/cook/procedural/ProceduralMeshRecipe.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/CookConfig.h>
#include <framework/asset/CookSettingsCodec.h>
#include <framework/serialization/PropertyCommon.h>
#include <framework/serialization/SerializationContext.h>

#include <algorithm>
#include <cmath>
#include <rapidjson/document.h>
#include <set>

namespace sky::aurora::cook {

    void RegisterMeshCookSettings()
    {
        auto *context = SerializationContext::Get();
        context->Register<MeshBuildConfig>("MeshCookSettings")
            .Member<&MeshBuildConfig::defaultMaterial>("defaultMaterial")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("Default Material")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(0))
            .Member<&MeshBuildConfig::tangents>("tangents")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("Keep Tangents")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(1))
            .Member<&MeshBuildConfig::optimize>("optimize")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("Optimize Mesh")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(2))
            .Member<&MeshBuildConfig::skinning>("skinning")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("Export Skinning")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(3))
            .Member<&MeshBuildConfig::mergeSubMeshesByMaterial>("mergeSubMeshesByMaterial")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("Merge SubMeshes")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(4))
            .Member<&MeshBuildConfig::lodLevels>("lodLevels")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("LOD Levels")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(5))
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_MIN), Any(1.0))
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_MAX), Any(8.0))
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_STEP), Any(1.0))
            .Member<&MeshBuildConfig::lodTargetRatio>("lodTargetRatio")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("LOD Target Ratio")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(6))
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_MIN), Any(0.05))
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_MAX), Any(0.95))
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_STEP), Any(0.05))
            .Member<&MeshBuildConfig::lodTargetError>("lodTargetError")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("LOD Target Error")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(7))
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_MIN), Any(0.001))
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_MAX), Any(1.0))
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_STEP), Any(0.005))
            .Member<&MeshBuildConfig::lodDistanceScale>("lodDistanceScale")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("LOD Distance Scale")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(8))
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_MIN), Any(0.1))
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_MAX), Any(100.0))
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_STEP), Any(0.5))
            .Member<&MeshBuildConfig::materialBindings>("materialBindings")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("Material Bindings")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(9));
    }

    bool ValidateMeshCookSettings(const MeshBuildConfig &config, std::string &error)
    {
        error.clear();
        if (config.lodLevels < 1 || config.lodLevels > 8) {
            error = "Mesh lodLevels must be an integer in [1, 8]";
            return false;
        }
        if (!std::isfinite(config.lodTargetRatio) || config.lodTargetRatio <= 0.0f || config.lodTargetRatio >= 1.0f) {
            error = "Mesh lodTargetRatio must be in (0, 1)";
            return false;
        }
        if (!std::isfinite(config.lodTargetError) || config.lodTargetError <= 0.0f || config.lodTargetError > 1.0f) {
            error = "Mesh lodTargetError must be in (0, 1]";
            return false;
        }
        if (!std::isfinite(config.lodDistanceScale) || config.lodDistanceScale <= 0.0f) {
            error = "Mesh lodDistanceScale must be positive";
            return false;
        }
        return true;
    }

    bool ResolveMeshCookSettingsFromRequest(const AssetBuildRequest &request, MeshBuildConfig &out, std::string &error)
    {
        error.clear();
        MeshBuildConfig candidate;
        if (const auto *resolved = request.resolvedSettings.GetAsConst<MeshBuildConfig>(); resolved != nullptr) {
            candidate = *resolved;
        } else if (!request.settings.empty()) {
            const auto *node = GetTypeNode(TypeInfoObj<MeshBuildConfig>::Get()->RtInfo());
            if (node != nullptr) {
                Any temp(candidate);
                if (!cook_settings::ApplyOverrideMap(node, request.settings, temp, error)) {
                    return false;
                }
                candidate = *temp.GetAsConst<MeshBuildConfig>();
            } else {
                const auto it = request.settings.find("materialBindings");
                if (it != request.settings.end()) {
                    candidate.materialBindings = it->second;
                }
            }
        }
        if (!ValidateMeshCookSettings(candidate, error)) {
            return false;
        }
        out = std::move(candidate);
        return true;
    }

    bool ResolveMeshCookSettingsFromCookConfig(const CookConfig &config, const std::string &target, MeshBuildConfig &out, std::string &error)
    {
        error.clear();
        MeshBuildConfig candidate;
        std::string     domainJson;
        if (!config.ResolveMergedDomainJson(target, "mesh", domainJson, &error)) {
            return false;
        }
        if (!domainJson.empty()) {
            const auto *node = GetTypeNode(TypeInfoObj<MeshBuildConfig>::Get()->RtInfo());
            if (node == nullptr) {
                error = "MeshCookSettings reflection is unavailable";
                return false;
            }
            Any temp(candidate);
            if (!cook_settings::ApplyJsonObject(node, domainJson, temp, false, error)) {
                return false;
            }
            candidate = *temp.GetAsConst<MeshBuildConfig>();
        }
        if (!ValidateMeshCookSettings(candidate, error)) {
            return false;
        }
        out = std::move(candidate);
        return true;
    }

    MeshCookStatus ResolveMeshSourceMaterials(const MeshBuildConfig          &config,
                                              std::span<const CookMeshSource> sources,
                                              std::string_view                bindings,
                                              std::vector<std::vector<Uuid>> &out)
    {
        std::map<std::string, Uuid> named;
        if (!bindings.empty()) {
            rapidjson::Document document;
            document.Parse(bindings.data(), bindings.size());
            if (document.HasParseError() || !document.IsObject() || document.MemberCount() > 8192)
                return {MeshCookError::InvalidData, "materialBindings must be a bounded JSON object string"};
            for (const auto &entry : document.GetObject()) {
                if (!entry.value.IsString() || !entry.name.GetStringLength())
                    return {MeshCookError::InvalidData, "materialBindings requires nonempty names and UUID strings"};
                const std::string_view value(entry.value.GetString(), entry.value.GetStringLength());
                Uuid                   id;
                if (!Uuid::TryParseCanonical(value, id))
                    return {MeshCookError::InvalidData, "materialBindings contains an invalid UUID"};
                if (!id || !named.emplace(std::string(entry.name.GetString(), entry.name.GetStringLength()), id).second)
                    return {MeshCookError::InvalidData, "materialBindings contains an empty UUID or duplicate name"};
            }
        }
        std::set<std::string>          used;
        std::vector<std::vector<Uuid>> candidate;
        for (const auto &source : sources) {
            if (source.materialNames.size() > 8192)
                return {MeshCookError::InvalidData, "Mesh material slots exceed the product limit"};
            std::vector<Uuid> supplied;
            if (!bindings.empty()) {
                for (const auto &name : source.materialNames) {
                    const auto found = named.find(name);
                    if (found == named.end())
                        return {MeshCookError::InvalidData, "materialBindings omits imported material: " + name};
                    supplied.push_back(found->second);
                    used.insert(name);
                }
            }
            std::vector<Uuid> slots;
            if (const auto status = ResolveMeshMaterials(config, static_cast<uint32_t>(source.materialNames.size()), supplied, slots); !status)
                return status;
            candidate.push_back(std::move(slots));
        }
        if (used.size() != named.size())
            return {MeshCookError::InvalidData, "materialBindings contains an unused material name"};
        out = std::move(candidate);
        return {};
    }

    MeshCookStatus PopulateProceduralMeshSource(ProceduralMeshResult &evaluated,
                                                std::string_view      sourceKey,
                                                CookMeshSource       &outSource,
                                                std::vector<Uuid>    &outExplicitMaterials)
    {
        outSource     = {};
        outSource.key = std::string(sourceKey);
        outExplicitMaterials.clear();
        outSource.materialNames.reserve(evaluated.materials.size());
        outExplicitMaterials.reserve(evaluated.materials.size());
        for (const auto &slot : evaluated.materials) {
            outSource.materialNames.push_back(slot.name);
            if (slot.assetUuid.empty()) {
                outExplicitMaterials.push_back(Uuid{});
            } else {
                Uuid parsed;
                if (!Uuid::TryParseCanonical(slot.assetUuid, parsed) || !parsed) {
                    return {MeshCookError::InvalidData, "Procedural mesh material slot '" + slot.name + "' has invalid assetUuid"};
                }
                outExplicitMaterials.push_back(parsed);
            }
        }
        outSource.primitives.reserve(evaluated.parts.size());
        for (auto &part : evaluated.parts) {
            MeshSourcePrimitive prim;
            prim.positions     = std::move(part.streams.positions);
            prim.normals       = std::move(part.streams.normals);
            prim.tangents      = std::move(part.streams.tangents);
            prim.uvs           = std::move(part.streams.uvs);
            prim.indices       = std::move(part.streams.indices);
            prim.materialIndex = part.materialIndex;
            prim.transform     = part.transform;
            outSource.primitives.push_back(std::move(prim));
        }
        return {};
    }

    MeshCookStatus ComputeMaterialSlotCount(size_t                           declaredSlotCount,
                                            std::span<const MeshSubMeshData> subMeshes,
                                            uint32_t                        &outSlotCount)
    {
        if (declaredSlotCount > 8192u) {
            return {MeshCookError::InvalidData, "Mesh material slots exceed the product limit"};
        }
        uint32_t slotCount = static_cast<uint32_t>(declaredSlotCount);
        for (const auto &sub : subMeshes) {
            if (sub.materialIndex >= 8192u) {
                return {MeshCookError::InvalidData, "Mesh material slots exceed the product limit"};
            }
            slotCount = std::max(slotCount, sub.materialIndex + 1u);
        }
        if (slotCount > 8192u) {
            return {MeshCookError::InvalidData, "Mesh material slots exceed the product limit"};
        }
        outSlotCount = slotCount;
        return {};
    }

    MeshCookStatus ResolveMeshMaterials(const MeshBuildConfig &config, uint32_t slotCount, std::span<const Uuid> supplied, std::vector<Uuid> &out)
    {
        if (slotCount > 8192 || supplied.size() > 8192)
            return {MeshCookError::InvalidData, "Mesh material slots exceed the product limit"};
        if (!supplied.empty()) {
            if (supplied.size() < slotCount || std::any_of(supplied.begin(), supplied.end(), [](const Uuid &id) { return !id; }))
                return {MeshCookError::InvalidData, "Mesh material slots are incomplete"};
            out.assign(supplied.begin(), supplied.end());
            return {};
        }
        if (!slotCount) {
            out.clear();
            return {};
        }
        Uuid fallback = config.defaultMaterial;
        if (!fallback) {
            const auto source = AssetDataBase::Get()->FindAsset("engine", FilePath(scene_assets::UNLIT));
            if (!source)
                return {MeshCookError::InvalidData, "Engine default mesh material is unavailable; configure defaultMaterial"};
            fallback = source->uuid;
        }
        out.assign(slotCount, fallback);
        return {};
    }

    MeshCookStatus ResolveSparseMeshMaterials(const MeshBuildConfig &config,
                                              uint32_t               slotCount,
                                              std::span<const Uuid>  explicitSlots,
                                              std::vector<Uuid>     &out)
    {
        if (slotCount > 8192u || explicitSlots.size() > 8192u) {
            return {MeshCookError::InvalidData, "Mesh material slots exceed the product limit"};
        }
        if (slotCount == 0u) {
            out.clear();
            return {};
        }
        const bool allExplicit =
            explicitSlots.size() >= slotCount &&
            std::all_of(explicitSlots.begin(), explicitSlots.begin() + slotCount, [](const Uuid &id) { return static_cast<bool>(id); });
        if (allExplicit) {
            return ResolveMeshMaterials(config, slotCount, explicitSlots.first(slotCount), out);
        }
        std::vector<Uuid> resolved;
        if (const auto status = ResolveMeshMaterials(config, slotCount, {}, resolved); !status) {
            return status;
        }
        const size_t overlayCount = std::min<size_t>(slotCount, explicitSlots.size());
        for (size_t i = 0; i < overlayCount; ++i) {
            if (explicitSlots[i]) {
                resolved[i] = explicitSlots[i];
            }
        }
        out = std::move(resolved);
        return {};
    }

} // namespace sky::aurora::cook
