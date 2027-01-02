#include "InstanceBatch.h"
#include "PipelineMath.h"
#include "SceneGiRenderer.h"
#include "SceneLightClusterer.h"
#include "ShaderSourcesFixture.h"
#include "SkinningBatch.h"
#include <algorithm>
#include <aurora/pipeline/SceneBlackboard.h>
#include <aurora/pipeline/ScenePostProcess.h>
#include <aurora/pipeline/SceneRenderPipeline.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <core/math/MathUtil.h>
#include <gtest/gtest.h>

namespace sky::aurora {
    namespace {
        struct TestBlackboardData {
            uint32_t value = 0;
        };

        Matrix4 MakePerspectiveProj(float fovDeg, float aspect, float zNear, float zFar, bool reverseZ)
        {
            const float f = 1.f / std::tan(fovDeg * 0.5f * 3.14159265f / 180.f);
            Matrix4     m{};
            m.v[0]  = f / aspect;
            m.v[5]  = f;
            m.v[11] = -1.f;
            if (reverseZ) {
                m.v[10] = zNear / (zFar - zNear);
                m.v[14] = (zFar * zNear) / (zFar - zNear);
            } else {
                m.v[10] = -zFar / (zFar - zNear);
                m.v[14] = -(zFar * zNear) / (zFar - zNear);
            }
            return m;
        }
    } // namespace

    TEST(SceneRenderPipelineTest, StageOrderAndMaskContract)
    {
        const auto stages = GetSceneRenderStageOrder();
        ASSERT_EQ(stages.size(), static_cast<size_t>(RenderStage::END));
        EXPECT_EQ(stages.front(), RenderStage::PRE_VIEW_COMPUTE);
        EXPECT_EQ(stages.back(), RenderStage::OVERLAY_AND_UI);
        RenderStageMask combined = 0;
        for (size_t i = 0; i < stages.size(); ++i) {
            EXPECT_EQ(static_cast<size_t>(stages[i]), i);
            const RenderStageMask bit = StageBit(stages[i]);
            EXPECT_NE(bit, 0u);
            EXPECT_FALSE(HasStage(combined, stages[i]));
            combined |= bit;
            EXPECT_TRUE(HasStage(combined, stages[i]));
        }
        EXPECT_EQ(StageBit(RenderStage::END), 0u);
        EXPECT_FALSE(HasStage(combined, RenderStage::END));
    }

    TEST(SceneRenderPipelineTest, BlackboardCustomSlotsAndStageViewContext)
    {
        SceneBlackboard             bb{};
        PreparedViewData            view{};
        constexpr auto              kSlotA = MakeSceneExtensionTypeId("test::SlotA");
        constexpr auto              kSlotB = MakeSceneExtensionTypeId("test::SlotB");
        auto                        first  = std::make_shared<TestBlackboardData>(TestBlackboardData{42u});
        auto                        second = std::make_shared<TestBlackboardData>(TestBlackboardData{99u});
        bb.extent                          = {1280, 720};
        bb.reverseDepth                    = true;
        bb.tsaaActive                      = true;
        bb.SetSlot(kSlotA, first);
        ASSERT_NE(bb.GetSlot<TestBlackboardData>(kSlotA), nullptr);
        EXPECT_EQ(bb.GetSlot<TestBlackboardData>(kSlotA)->value, 42u);
        EXPECT_EQ(bb.GetSlot<TestBlackboardData>(kSlotB), nullptr);
        bb.SetSlot(kSlotA, second);
        EXPECT_EQ(bb.GetSlot<TestBlackboardData>(kSlotA)->value, 99u);

        const auto stageCtx = bb.MakeStageViewContext(view);
        EXPECT_EQ(stageCtx.extent.width, 1280u);
        EXPECT_EQ(stageCtx.extent.height, 720u);
        EXPECT_TRUE(stageCtx.reverseDepth);
        EXPECT_TRUE(stageCtx.tsaaActive);
        ASSERT_NE(stageCtx.GetSlot<TestBlackboardData>(kSlotA), nullptr);
        EXPECT_EQ(stageCtx.GetSlot<TestBlackboardData>(kSlotA)->value, 99u);
        EXPECT_EQ(stageCtx.GetSlot<TestBlackboardData>(kSlotB), nullptr);
        stageCtx.SetSlot(kSlotB, first);
        ASSERT_NE(bb.GetSlot<TestBlackboardData>(kSlotB), nullptr);
        EXPECT_EQ(bb.GetSlot<TestBlackboardData>(kSlotB)->value, 42u);
    }

    TEST(SceneRenderPipelineTest, TypedSnapshotsValidateThroughPipeline)
    {
        auto pipeline = CreateSceneRenderPipeline(Name("scene"), ShaderResources{.sources = TestShaderSources()});
        ASSERT_NE(pipeline, nullptr);

        {
            auto viewSnap                       = std::make_shared<SceneViewSnapshot>();
            viewSnap->settings.hdr              = 1;
            viewSnap->settings.tsaa.mode        = SceneTsaaMode::TSAA;
            FrameExtensionPayload payload{};
            payload.feature                      = Name("scene");
            payload.outputs                      = {ViewportId{0, 1}};
            payload.conservativeRasterVisibility = true;
            payload.snapshot                     = viewSnap;
            EXPECT_FALSE(pipeline->Validate(payload).has_value());

            payload.conservativeRasterVisibility = false;
            EXPECT_TRUE(pipeline->Validate(payload).has_value());
        }
        {
            auto decalSnap = std::make_shared<SceneDecalSnapshot>();
            SceneDecalDesc d;
            d.world = RenderIdentityMatrix();
            decalSnap->decals.push_back(d);
            FrameExtensionPayload payload{};
            payload.feature  = Name("scene");
            payload.outputs  = {ViewportId{0, 1}};
            payload.snapshot = decalSnap;
            EXPECT_FALSE(pipeline->Validate(payload).has_value());

            decalSnap->decals[0].pattern = SceneDecalPattern::END;
            EXPECT_TRUE(pipeline->Validate(payload).has_value());
        }
        {
            auto postSnap                 = std::make_shared<ScenePostProcessSnapshot>();
            postSnap->settings.gtao.enabled = true;
            postSnap->settings.ssr.enabled  = true;
            FrameExtensionPayload payload{};
            payload.feature  = Name("scene");
            payload.outputs  = {ViewportId{0, 1}};
            payload.snapshot = postSnap;
            EXPECT_FALSE(pipeline->Validate(payload).has_value());

            postSnap->settings.ssr.intensity = 2.0f;
            EXPECT_TRUE(pipeline->Validate(payload).has_value());
        }
        {
            auto hlSnap = std::make_shared<SceneHighlightSnapshot>();
            hlSnap->entities.push_back(RenderEntityRef{.scene = {0, 1}, .entity = {1, 1}});
            FrameExtensionPayload payload{};
            payload.feature  = Name("scene");
            payload.outputs  = {ViewportId{0, 1}};
            payload.snapshot = hlSnap;
            EXPECT_FALSE(pipeline->Validate(payload).has_value());

            hlSnap->style.width = 9.0f;
            EXPECT_TRUE(pipeline->Validate(payload).has_value());
        }
    }

    TEST(SceneRenderPipelineTest, FlatClustererReusesScratchAndCullsBehindCameraLights)
    {
        PreparedViewData view;
        view.view.view       = Matrix4::Identity();
        view.view.projection = MakePerspectiveProj(60.f, 16.f / 9.f, 0.5f, 500.f, false);
        view.view.depthMode  = RenderDepthMode::FORWARD;

        const auto derivedStd = DeriveClusteredLightGridConfig(view.view);
        EXPECT_NEAR(derivedStd.zNear, 0.5f, 1e-2f);
        EXPECT_NEAR(derivedStd.zFar, 500.f, 1.f);

        ViewDesc revView   = view.view;
        revView.projection = MakePerspectiveProj(60.f, 16.f / 9.f, 0.5f, 500.f, true);
        revView.depthMode  = RenderDepthMode::REVERSE;
        const auto derivedRev = DeriveClusteredLightGridConfig(revView);
        EXPECT_NEAR(derivedRev.zNear, 0.5f, 1e-2f);
        EXPECT_NEAR(derivedRev.zFar, 500.f, 1.f);

        // Place a punctual light strictly behind the camera (+Z in RH -Z forward view).
        PreparedPointLight behind;
        behind.light.kind      = RenderLightKind::POINT;
        behind.light.color     = {1.f, 1.f, 1.f};
        behind.light.intensity = 10.f;
        behind.light.range     = 5.f;
        behind.position        = {0.f, 0.f, 40.f};
        view.lights.push_back(behind);

        ClusteredLightScratch       scratch;
        ClusteredLightBuffers       buffers;
        shared::SceneLightingParams params{};
        std::string                 error;
        ASSERT_TRUE(BuildLightClusters(view, derivedStd, buffers, params, error, &scratch)) << error;
        const uint32_t clusterCount = derivedStd.gridX * derivedStd.gridY * derivedStd.gridZ;
        uint32_t       binnedCount  = 0;
        for (uint32_t ci = 0; ci < clusterCount; ++ci) {
            binnedCount += static_cast<uint32_t>(buffers.clusters[ci].y);
        }
        EXPECT_EQ(binnedCount, 0u);

        // Add a light in front of camera and run twice reusing scratch to verify deterministic reuse.
        PreparedPointLight front = behind;
        front.position           = {0.f, 0.f, -20.f};
        view.lights.push_back(front);
        ASSERT_TRUE(BuildLightClusters(view, derivedStd, buffers, params, error, &scratch)) << error;
        const auto firstClusters = buffers.clusters;
        ASSERT_TRUE(BuildLightClusters(view, derivedStd, buffers, params, error, &scratch)) << error;
        EXPECT_EQ(buffers.clusters.size(), firstClusters.size());
        uint32_t frontBinned = 0;
        for (uint32_t ci = 0; ci < clusterCount; ++ci) {
            frontBinned += static_cast<uint32_t>(buffers.clusters[ci].y);
        }
        EXPECT_GT(frontBinned, 0u);
    }

    TEST(SceneRenderPipelineTest, DecalScreenScissorTightensVisibleAndCullsOffscreen)
    {
        const Matrix4  vp = MakePerspectiveProj(60.f, 1.f, 0.5f, 100.f, false);
        const Extent2D ext{1000, 1000};

        // Small 2m decal centered at z = -20 should produce a tight scissor much smaller than full screen.
        Matrix4 centered  = RenderIdentityMatrix();
        centered.v[0]     = 2.f;
        centered.v[5]     = 2.f;
        centered.v[10]    = 2.f;
        centered.v[12]    = 0.f;
        centered.v[13]    = 0.f;
        centered.v[14]    = -20.f;
        Rect2D scissor{};
        ASSERT_TRUE(ComputeUnitBoxScreenScissor(vp, centered, ext, scissor));
        EXPECT_GT(scissor.offset.x, 300);
        EXPECT_GT(scissor.offset.y, 300);
        EXPECT_LT(scissor.extent.width, 300u);
        EXPECT_LT(scissor.extent.height, 300u);

        // Decal strictly behind camera (+Z) must be culled.
        Matrix4 behind = centered;
        behind.v[14]   = 20.f;
        EXPECT_FALSE(ComputeUnitBoxScreenScissor(vp, behind, ext, scissor));

        // Decal far to the right outside frustum must be culled.
        Matrix4 offRight = centered;
        offRight.v[12]   = 100.f;
        EXPECT_FALSE(ComputeUnitBoxScreenScissor(vp, offRight, ext, scissor));

        // Camera inside decal box falls back conservatively to full viewport.
        Matrix4 surrounding = RenderIdentityMatrix();
        surrounding.v[0]    = 20.f;
        surrounding.v[5]    = 20.f;
        surrounding.v[10]   = 20.f;
        ASSERT_TRUE(ComputeUnitBoxScreenScissor(vp, surrounding, ext, scissor));
        EXPECT_EQ(scissor.offset.x, 0);
        EXPECT_EQ(scissor.offset.y, 0);
        EXPECT_EQ(scissor.extent.width, ext.width);
        EXPECT_EQ(scissor.extent.height, ext.height);
    }

    TEST(SceneRenderPipelineTest, SsrClipsRaysReflectingTowardCameraNearPlane)
    {
        const Matrix4      vp = MakePerspectiveProj(60.f, 1.f, 0.5f, 100.f, false);
        const Extent2D     ext{32, 32};
        std::vector<float> depth(32u * 32u, 1.f);
        // Place a wall on the right half (x >= 0 -> u >= 0.5) at z = -6 (clipZ = (100*6 - 50) / (99.5*6) ~= 0.92127).
        const float wallClipZ = (100.f * 6.f - 50.f) / (99.5f * 6.f);
        for (uint32_t y = 0; y < 32u; ++y) {
            for (uint32_t x = 16u; x < 32u; ++x) {
                depth[y * 32u + x] = wallClipZ;
            }
        }
        const auto hiZ = BuildHiZPyramidCpu(depth, ext, false);

        SceneSsrSettings ssr;
        ssr.enabled     = true;
        ssr.maxDistance = 40.f; // Reflection endpoint reaches z > 0 (behind camera -> clipEnd.w < 0!)
        ssr.thickness   = 2.5f;
        ssr.maxSteps    = 32;

        float hitU = 0.f, hitV = 0.f, hitT = 0.f;
        // Start on left side (x = -1, z = -10) heading toward camera (+Z) and right (+X) across wall at z = -6.
        const float invLen = 1.f / std::sqrt(0.35f * 0.35f + 1.f);
        EXPECT_TRUE(TraceHiZSsrCpu(hiZ, {-1.f, 0.f, -10.f}, {0.35f * invLen, 0.f, 1.f * invLen}, vp, ssr, hitU, hitV, hitT));
        EXPECT_GT(hitU, 0.5f);
        EXPECT_GT(hitT, 0.f);
        EXPECT_LT(hitT, 1.f);
    }

    TEST(SceneRenderPipelineTest, HighlightSelectionMaskVariantsCompileAcrossTargets)
    {
        const auto files = TestShaderSources();
        ASSERT_TRUE(files);
        ShaderCompilerSlang compiler;
#if defined(_WIN32)
        constexpr ShaderTarget kTargets[] = {ShaderTarget::SPIRV, ShaderTarget::DXIL, ShaderTarget::MSL};
#else
        constexpr ShaderTarget kTargets[] = {ShaderTarget::SPIRV, ShaderTarget::MSL};
#endif
        for (const ShaderTarget target : kTargets) {
            for (const int mode : {0, 1, 2}) {
                SCOPED_TRACE(static_cast<int>(target));
                SCOPED_TRACE(mode);
                ShaderCompileDesc desc;
                ASSERT_TRUE(files->ReadFile("aurora/pipeline/SelectionMask.slang", desc.source));
                ShaderVariant variant;
                if (mode == 1)
                    variant.entries.push_back({Name("SKINNED"), 1});
                if (mode == 2)
                    variant.entries.push_back({Name("INSTANCED"), 1});
                desc.sourcePath = "aurora/pipeline/SelectionMask.slang";
                desc.entry      = "VSMain";
                desc.stage      = ShaderStageFlagBit::VS;
                desc.target     = target;
                desc.fileSystem = files.get();
                desc.variant    = variant.entries.empty() ? nullptr : &variant;
                ShaderCompileResult result;
                ASSERT_TRUE(compiler.Compile(desc, result)) << result.errorInfo;
                if (mode == 1) {
                    ASSERT_EQ(result.reflection.vertexInputs.size(), 3u);
                    EXPECT_EQ(result.reflection.vertexInputs[0].semantic, "POSITION");
                    EXPECT_EQ(result.reflection.vertexInputs[1].semantic, "JOINTS");
                    EXPECT_EQ(result.reflection.vertexInputs[2].semantic, "WEIGHTS");
                    const bool hasSkin = std::ranges::any_of(result.reflection.resources, [](const auto &res) {
                        return res.set == shared::SkinningBatchBindings::gSkinningPalette.set &&
                               res.binding == shared::SkinningBatchBindings::gSkinningPalette.binding;
                    });
                    EXPECT_TRUE(hasSkin);
                } else if (mode == 2) {
                    ASSERT_EQ(result.reflection.vertexInputs.size(), 1u);
                    const bool hasInst = std::ranges::any_of(result.reflection.resources, [](const auto &res) {
                        return res.set == shared::InstanceBatchBindings::gInstanceTransforms.set &&
                               res.binding == shared::InstanceBatchBindings::gInstanceTransforms.binding;
                    });
                    EXPECT_TRUE(hasInst);
                }
            }
        }
    }

    TEST(SceneRenderPipelineTest, GiRendererLifecycleCleanupIsSafeOnEmptyAndDestroyedViews)
    {
        SceneGiRenderer gi;
        EXPECT_EQ(gi.ActiveHistoryCount(), 0u);
        gi.OnFrameDiscarded(1u);
        gi.OnViewDestroyed(ViewId{0, 1});
        gi.OnSceneDestroyed(SceneId{0, 1});
        gi.Reset();
        EXPECT_EQ(gi.ActiveHistoryCount(), 0u);
    }

} // namespace sky::aurora
