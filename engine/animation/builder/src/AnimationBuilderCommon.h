//
// Created on 2026/12/29.
//

#pragma once

#include <animation/assets/AnimationAsset.h>
#include <animation/assets/GraphAsset.h>
#include <animation/assets/SkeletonAsset.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetDataBase.h>

#include <string>
#include <string_view>

namespace sky::animation {

    inline std::string_view InferAnimationExtensionType(std::string_view ext) noexcept
    {
        if (ext == ".skeleton") {
            return AssetTraits<Skeleton>::ASSET_TYPE;
        }
        if (ext == ".anim") {
            return AssetTraits<AnimationClip>::ASSET_TYPE;
        }
        if (ext == ".graph") {
            return AssetTraits<GraphAsset>::ASSET_TYPE;
        }
        return {};
    }

    inline bool VerifyAnimationAssetDependencyType(const Uuid      &id,
                                                   std::string_view expectedType,
                                                   bool             requireRegistered,
                                                   std::string     *outActualType = nullptr)
    {
        if (!id) {
            return false;
        }
        auto *db = AssetDataBase::Get();
        if (db == nullptr) {
            return !requireRegistered;
        }
        if (const auto src = db->FindAsset(id)) {
            std::string_view resolved;
            if (auto *mgr = AssetBuilderManager::Get()) {
                if (auto *builder = mgr->QueryBuilder(src->ext)) {
                    resolved = builder->QueryType(src->ext);
                }
            }
            if (resolved.empty()) {
                resolved = InferAnimationExtensionType(src->ext);
            }
            if (outActualType != nullptr) {
                *outActualType = std::string(resolved);
            }
            return requireRegistered ? (resolved == expectedType) : (resolved.empty() || resolved == expectedType);
        }
        GeneratedAssetRecord rec;
        if (db->GetGenerated(id, rec)) {
            if (outActualType != nullptr) {
                *outActualType = rec.type;
            }
            if (!rec.active) {
                return false;
            }
            return requireRegistered ? (rec.type == expectedType) : (rec.type.empty() || rec.type == expectedType);
        }
        return !requireRegistered;
    }

} // namespace sky::animation
