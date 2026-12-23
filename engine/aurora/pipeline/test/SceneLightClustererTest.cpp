//
// Created on 2026/12/15.
//

#include "SceneLightClusterer.h"
#include "SceneShadow.h"

#include <aurora/pipeline/SceneGi.h>
#include <cmath>
#include <core/math/MathUtil.h>
#include <cstring>
#include <gtest/gtest.h>

namespace sky::aurora {
    namespace {
        PreparedViewData MakeClusterTestView()
        {
            PreparedViewData view;
            view.view.view       = Matrix4::Identity();
            view.view.projection = MakePerspective(60.f * 3.14159265f / 180.f, 16.f / 9.f, 0.25f, 2000.f);
            return view;
        }
    } // namespace

    TEST(SceneLightClustererTest, SupportsHundredsOfLightsAndBinsPunctualLightsIntoFrustumClusters)
    {
        auto view = MakeClusterTestView();
        // 1 directional sun + 64 streetlamp point lights distributed across the view frustum.
        PreparedPointLight sun;
        sun.light.kind      = RenderLightKind::DIRECTIONAL;
        sun.light.direction = {0.3f, -0.9f, -0.2f};
        sun.light.color     = {1.f, 0.95f, 0.85f};
        sun.light.intensity = 3.f;
        view.lights.push_back(sun);

        for (uint32_t i = 0; i < 64; ++i) {
            PreparedPointLight lamp;
            lamp.light.kind      = RenderLightKind::POINT;
            lamp.light.color     = {1.f, 0.8f, 0.5f};
            lamp.light.intensity = 5.f;
            lamp.light.range     = 25.f;
            const float x        = (static_cast<float>(i % 8) - 3.5f) * 20.f;
            const float z        = -15.f - static_cast<float>(i / 8) * 25.f;
            lamp.position        = {x, 5.f, z};
            view.lights.push_back(lamp);
        }

        ClusteredLightBuffers       buffers;
        shared::SceneLightingParams params{};
        ClusteredLightGridConfig    config{};
        std::string                 error;
        ASSERT_TRUE(BuildLightClusters(view, config, buffers, params, error)) << error;
        EXPECT_EQ(buffers.totalLights, 65u);
        EXPECT_EQ(buffers.directionalCount, 1u);
        EXPECT_EQ(buffers.lights.size(), 65u * 4u);
        EXPECT_FLOAT_EQ(params.lightCount.x, 65.f);
        EXPECT_FLOAT_EQ(params.lightCount.y, 1.f); // Clustered mode active (> 8 lights)
        EXPECT_FLOAT_EQ(params.clusterGrid.w, 1.f);

        const uint32_t clusterCount = config.gridX * config.gridY * config.gridZ;
        ASSERT_GT(buffers.clusters.size(), clusterCount);
        uint32_t nonEmptyClusters = 0;
        for (uint32_t ci = 0; ci < clusterCount; ++ci) {
            const uint32_t count = static_cast<uint32_t>(buffers.clusters[ci].y);
            if (count > 0) {
                ++nonEmptyClusters;
                const uint32_t offset = static_cast<uint32_t>(buffers.clusters[ci].x);
                EXPECT_GE(offset, clusterCount);
                EXPECT_LT(offset + (count + 3u) / 4u, buffers.clusters.size() + 1u);
            }
        }
        EXPECT_GT(nonEmptyClusters, 0u);
        EXPECT_LT(nonEmptyClusters, clusterCount);
    }

    TEST(SceneLightClustererTest, ClipmapGiOriginSnapsToVoxelGridAroundCamera)
    {
        SceneGiSettings settings;
        settings.spacing      = 4.f;
        settings.countX       = 8;
        settings.countY       = 4;
        settings.countZ       = 8;
        settings.followCamera = 1;

        const Vector3 originA = ComputeClipmapGiOrigin({100.2f, 12.1f, -249.8f}, settings);
        const Vector3 originB = ComputeClipmapGiOrigin({101.8f, 13.4f, -248.2f}, settings);
        // Sub-voxel camera motion keeps identical snapped origin (zero temporal probe swimming).
        EXPECT_FLOAT_EQ(originA.x, originB.x);
        EXPECT_FLOAT_EQ(originA.y, originB.y);
        EXPECT_FLOAT_EQ(originA.z, originB.z);
        EXPECT_FLOAT_EQ(std::fmod(std::abs(originA.x), settings.spacing), 0.f);

        // Moving by > 1 voxel advances origin cleanly by spacing.
        const Vector3 originC = ComputeClipmapGiOrigin({104.5f, 12.1f, -250.3f}, settings);
        EXPECT_FLOAT_EQ(originC.x, originA.x + settings.spacing);
    }

    TEST(SceneLightClustererTest, RotatedClipViewProjectionMatchesShaderClusterIndexAndExternalShadowCasters)
    {
        auto view = MakeClusterTestView();
        PreparedPointLight sun;
        sun.light.kind       = RenderLightKind::DIRECTIONAL;
        sun.light.direction  = {0.2f, -0.9f, -0.3f};
        sun.light.color      = {1.f, 1.f, 1.f};
        sun.light.intensity  = 3.f;
        sun.light.castShadow = true;
        view.lights.push_back(sun);

        // Place a small point light in the upper-right quadrant (x > 0, y > 0, z = -20).
        PreparedPointLight lamp;
        lamp.light.kind      = RenderLightKind::POINT;
        lamp.light.color     = {1.f, 0.5f, 0.2f};
        lamp.light.intensity = 4.f;
        lamp.light.range     = 1.f;
        lamp.position        = {5.f, 4.f, -20.f};
        view.lights.push_back(lamp);

        // Apply sceneToLogical Y-flip + 90-degree mobile swapchain rotation (logicalToClip).
        Matrix4 sceneToLogical = Matrix4::Identity();
        sceneToLogical.v[5]    = -1.f;
        Matrix4 rot90          = Matrix4::Identity();
        rot90.v[0]             = 0.f;
        rot90.v[1]             = 1.f;
        rot90.v[4]             = -1.f;
        rot90.v[5]             = 0.f;
        const Matrix4 clipVp   = rot90 * sceneToLogical * view.view.projection * view.view.view;

        ClusteredLightBuffers       buffers;
        shared::SceneLightingParams params{};
        ClusteredLightGridConfig    config{};
        std::string                 error;
        ASSERT_TRUE(BuildLightClusters(view, config, buffers, params, error, nullptr, &clipVp, true)) << error;
        // External shadow caster flag selects directional shadow light even when view.shadowCasters is empty.
        EXPECT_EQ(buffers.shadowLightIndex, 1u);

        // Contributor-only CSM cascade fitting must produce valid non-identity directional projections and splits.
        const auto csm = BuildDirectionalShadowCascades(view, buffers.shadowLight, true);
        ASSERT_TRUE(std::holds_alternative<ShadowCascadePlan>(csm));
        const auto &plan = std::get<ShadowCascadePlan>(csm);
        EXPECT_GT(plan.splits.x, 0.f);
        EXPECT_GT(plan.splits.y, plan.splits.x);
        const Matrix4 identity = RenderIdentityMatrix();
        EXPECT_NE(std::memcmp(plan.cascades[0].projection.v, identity.v, sizeof(identity.v)), 0);

        // Compute the exact cluster cell that LitPbr.slang / LitShading.slang reads for lamp.position.
        const Vector4 clipPos = clipVp * Vector4{lamp.position.x, lamp.position.y, lamp.position.z, 1.f};
        const float   u       = std::clamp((clipPos.x / clipPos.w) * 0.5f + 0.5f, 0.f, 1.f);
        const float   v       = std::clamp((clipPos.y / clipPos.w) * 0.5f + 0.5f, 0.f, 1.f);
        const uint32_t cx     = std::min<uint32_t>(static_cast<uint32_t>(u * config.gridX), config.gridX - 1u);
        const uint32_t cy     = std::min<uint32_t>(static_cast<uint32_t>(v * config.gridY), config.gridY - 1u);
        const float    zf     = std::floor(std::log(20.f) * params.clusterProjection.z + params.clusterProjection.w);
        const uint32_t cz     = static_cast<uint32_t>(std::clamp(zf, 0.f, static_cast<float>(config.gridZ - 1u)));
        const uint32_t idx    = (cz * config.gridY + cy) * config.gridX + cx;
        EXPECT_GE(static_cast<uint32_t>(buffers.clusters[idx].y), 1u);
    }
} // namespace sky::aurora
