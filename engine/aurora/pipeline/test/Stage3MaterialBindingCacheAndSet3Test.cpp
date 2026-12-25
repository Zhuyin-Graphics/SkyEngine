// Blind tests for Stage 3 MaterialBindingCache, SceneDynamicBatchUploader, and Set-3 built-in shader reflection budgets.

#include "InstanceBatch.h"
#include "PbrMaterialBlock.h"
#include "PreviousInstanceBatch.h"
#include "PreviousSkin.h"
#include "ShaderSourcesFixture.h"
#include "SkinningBatch.h"

#include <aurora/pipeline/MaterialBindingCache.h>
#include <aurora/pipeline/SceneDynamicBatchUploader.h>
#include <aurora/rdg/FrameBindings.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/PreparedFrameTypes.h>
#include <aurora/resource/MaterialSchema.h>
#include <aurora/rhi/ShaderArtifact.h>
#include <aurora/rhi/ShaderReflection.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <core/math/Matrix4.h>
#include <core/math/Vector4.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::aurora;

static_assert(sizeof(SceneObjectGpuData) == 160u);
static_assert(alignof(SceneObjectGpuData) >= 16u);
static_assert(kSceneObjectFloat4Stride == 10u);
static_assert(sizeof(SceneObjectGpuData) == kSceneObjectFloat4Stride * 16u);
static_assert(std::is_trivially_copyable_v<SceneObjectGpuData>);

namespace {

    struct FakeShaderRecord {
        std::shared_ptr<const ShaderReflection>     reflection;
        std::shared_ptr<const ShaderParameterTable> parameters;
    };

    struct RecordedUpload {
        RasterBufferRange      range;
        BufferUsageFlags       usage;
        uint64_t               alignment = 0u;
        std::vector<std::byte> bytes;
    };

    class Stage3FakeFrameGraphServices final : public FrameGraphServices {
    public:
        ShaderHandle RegisterShader(ShaderReflection refl, uint32_t epoch = 1u)
        {
            refl.kind         = ShaderReflectionKind::PROGRAM;
            refl.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
            refl.complete     = true;
            if (!refl.stages.value) {
                refl.stages = ShaderStageFlagBit::VS | ShaderStageFlagBit::FS;
            }
            for (auto &res : refl.resources) {
                if (!res.stages.value) {
                    res.stages = ShaderStageFlagBit::VS | ShaderStageFlagBit::FS;
                }
                if (res.declarationOwner.empty()) {
                    res.declarationOwner = "stage3/test";
                }
                refl.nativeBindings.push_back({res.set, res.binding, ShaderStageFlagBit::FS, res.binding,
                                               ShaderNativeCategory::DESCRIPTOR, res.set, res.count});
            }
            if (refl.declarations.empty()) {
                refl.declarations = refl.resources;
            }
            if (refl.declaredBlocks.empty()) {
                refl.declaredBlocks = refl.blocks;
            }
            auto        params = std::make_shared<ShaderParameterTable>();
            std::string err;
            (void)BuildShaderParameterTable(refl, 1u, {}, *params, err);
            const ShaderHandle handle{nextShaderId++, 1u, epoch};
            shaders.emplace(handle, FakeShaderRecord{std::make_shared<const ShaderReflection>(std::move(refl)), std::move(params)});
            return handle;
        }

        const FrameBuildInputs &GetInputs() const override
        {
            return inputs;
        }

        std::optional<FrameRenderTarget> GetOutput(ViewportId) const override
        {
            return {};
        }

        std::optional<GraphImageHandle> ResolveViewOutput(ViewOutputRef) const override
        {
            return {};
        }

        std::optional<GraphImageHandle> ResolveImage(const RenderResourceKey &) const override
        {
            return {};
        }

        std::variant<FrameError, ShaderHandle> CreateShader(const RenderTechniqueData &) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Unused in unit test"};
        }

        std::shared_ptr<const ShaderReflection> GetShaderReflection(ShaderHandle handle) const noexcept override
        {
            const auto it = shaders.find(handle);
            return it == shaders.end() ? nullptr : it->second.reflection;
        }

        std::shared_ptr<const ShaderParameterTable> GetShaderParameterTable(ShaderHandle handle) const noexcept override
        {
            const auto it = shaders.find(handle);
            return it == shaders.end() ? nullptr : it->second.parameters;
        }

        std::variant<FrameError, SamplerHandle> CreateSampler(const Sampler::Descriptor &) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Unused in unit test"};
        }

        std::optional<BackendSamplerDesc> GetSamplerDesc(SamplerHandle handle) const noexcept override
        {
            return handle.IsValid() ? std::optional<BackendSamplerDesc>{BackendSamplerDesc{}} : std::nullopt;
        }

        std::variant<FrameError, RasterBufferRange>
        Upload(std::span<const std::byte> bytes, BufferUsageFlags usage, uint64_t alignment = 0u) override
        {
            if (failUploads) {
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Injected upload failure"};
            }
            const RasterBufferRange range{GraphBufferHandle{activeGraphId, nextUploadBufferIdx++}, 0u, bytes.size()};
            uploads.push_back(RecordedUpload{range, usage, alignment, std::vector<std::byte>(bytes.begin(), bytes.end())});
            return range;
        }

        std::variant<FrameError, RasterUniformBinding>
        WriteUniform(uint32_t set, uint32_t binding, std::span<const std::byte> bytes, ShaderResourceType) override
        {
            const auto uploaded = Upload(bytes, BufferUsageFlagBit::UNIFORM, 256u);
            if (const auto *err = std::get_if<FrameError>(&uploaded)) {
                return *err;
            }
            return RasterUniformBinding{set, binding, std::get<RasterBufferRange>(uploaded), 0u};
        }

        std::variant<FrameError, FrameBindingGroupUse>
        InternBindingGroup(ShaderHandle shader, uint32_t set, RasterBindingDraft resources) override
        {
            ++internCalls;
            return FrameGraphServices::InternBindingGroup(shader, set, std::move(resources));
        }

        FrameBuildInputs                                                                         inputs;
        uint64_t                                                                                 activeGraphId       = 1u;
        uint32_t                                                                                 nextShaderId        = 1u;
        uint32_t                                                                                 nextUploadBufferIdx = 10u;
        uint64_t                                                                                 internCalls         = 0u;
        bool                                                                                     failUploads         = false;
        std::unordered_map<ShaderHandle, FakeShaderRecord, BackendHandleHash<ShaderHandleTag>>   shaders;
        std::vector<RecordedUpload>                                                              uploads;
    };

    ShaderReflection MakeFullPbrSet2ProgramReflection()
    {
        return shared::GetPbrMaterialBlockReflection();
    }

    // Strips normal (binding 2), ORM (binding 3), and emissive (binding 4) like an alpha-masked Shadow/Motion shader.
    ShaderReflection MakeStrippedShadowSet2ProgramReflection()
    {
        auto refl = shared::GetPbrMaterialBlockReflection();
        std::erase_if(refl.resources, [](const ShaderResource &r) {
            return r.set == 2u && (r.binding == 2u || r.binding == 3u || r.binding == 4u);
        });
        return refl;
    }

    ShaderReflection MakeZeroSet2ProgramReflection()
    {
        ShaderReflection refl;
        refl.resources = {
            {.name          = "gSceneObjects",
             .type          = ShaderResourceType::STORAGE_BUFFER,
             .set           = 3u,
             .binding       = 0u,
             .count         = 1u,
             .texture       = {.dimension = ShaderTextureDimension::BUFFER},
             .access        = ShaderResourceAccess::READ_ONLY,
             .bufferKind    = ShaderBufferKind::STRUCTURED,
             .elementStride = 16u,
             .stages        = ShaderStageFlagBit::VS},
        };
        return refl;
    }

    ShaderReflection MakeSet3Reflection(bool withSkin, bool withPrevSkin, bool withInst, bool withPrevInst)
    {
        ShaderReflection refl = MakeZeroSet2ProgramReflection();
        const auto       add  = [&](const ShaderReflection &extra) {
            for (const auto &res : extra.resources) {
                refl.resources.push_back(res);
            }
        };
        if (withSkin) {
            add(shared::GetSkinningBatchReflection());
        }
        if (withPrevSkin) {
            add(shared::GetPreviousSkinReflection());
        }
        if (withInst) {
            add(shared::GetInstanceBatchReflection());
        }
        if (withPrevInst) {
            add(shared::GetPreviousInstanceBatchReflection());
        }
        return refl;
    }

    MaterialBindingQuery MakeFullPbrQuery(ShaderHandle                                           shader,
                                          MaterialInstanceResHandle                              instance,
                                          uint64_t                                               graphId,
                                          uint64_t                                               instVer,
                                          uint64_t                                               tplVer,
                                          uint64_t                                               texHash,
                                          std::span<const std::pair<uint32_t, GraphImageHandle>> textures,
                                          std::span<const std::pair<uint32_t, SamplerHandle>>    samplers)
    {
        MaterialBindingQuery q;
        q.shader             = shader;
        q.instance           = instance;
        q.instanceVersion    = instVer;
        q.templateVersion    = tplVer;
        q.textureVersionHash = texHash;
        q.usesBindless       = false;
        q.paramBuffer        = GraphBufferHandle{graphId, 0u};
        q.paramOffset        = 256u;
        q.paramSize          = sizeof(shared::PbrMaterialParams);
        q.uniformBinding     = 0u;
        q.textures           = textures;
        q.samplers           = samplers;
        return q;
    }

    std::shared_ptr<RenderSkinningData> MakeSkinData(uint32_t jointPairs, float offsetX)
    {
        auto skin = std::make_shared<RenderSkinningData>();
        skin->matrices.resize(static_cast<size_t>(jointPairs) * 2u, RenderIdentityMatrix());
        skin->matrices[0].v[12] = offsetX;
        return skin;
    }

    std::shared_ptr<RenderInstanceData> MakeInstanceData(uint32_t instanceCount, float stepX)
    {
        auto inst      = std::make_shared<RenderInstanceData>();
        inst->revision = 1u;
        inst->transforms.reserve(instanceCount);
        for (uint32_t i = 0; i < instanceCount; ++i) {
            Matrix4 m = RenderIdentityMatrix();
            m.v[12]   = stepX * static_cast<float>(i);
            inst->transforms.push_back(m);
        }
        return inst;
    }

} // namespace

TEST(Stage3MaterialBindingCacheTest, CrossStageAndCrossFrameCacheHitsPreserveExactValidity)
{
    Stage3FakeFrameGraphServices services;
    const ShaderHandle           opaqueShader = services.RegisterShader(MakeFullPbrSet2ProgramReflection(), 1u);
    const MaterialInstanceResHandle inst{4u, 1u};

    const std::array<std::pair<uint32_t, GraphImageHandle>, 4> f1Tex = {{
        {1u, GraphImageHandle{1u, 1u}},
        {2u, GraphImageHandle{1u, 2u}},
        {3u, GraphImageHandle{1u, 3u}},
        {4u, GraphImageHandle{1u, 4u}},
    }};
    const std::array<std::pair<uint32_t, SamplerHandle>, 1> samplers = {{{5u, SamplerHandle{1u, 1u, 1u}}}};

    MaterialBindingCache cache;
    cache.BeginFrame(1u, 1u);

    const auto q1 = MakeFullPbrQuery(opaqueShader, inst, 1u, 10u, 20u, 0xCAFEull, f1Tex, samplers);

    // First stage in frame 1 misses and builds Set-2 group.
    const auto r1 = cache.Resolve(services, q1);
    ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(r1)) << std::get<FrameError>(r1).message;
    const auto &use1 = std::get<FrameBindingGroupUse>(r1);
    ASSERT_NE(use1.group, nullptr);
    EXPECT_EQ(cache.GetStats().misses, 1u);
    EXPECT_EQ(cache.GetStats().hits, 0u);
    EXPECT_EQ(cache.GetStats().cachedEntries, 1u);

    FrameBindingGroups groups{};
    groups[2] = use1;
    EXPECT_FALSE(ValidateBindingGroups(opaqueShader, groups).has_value());

    // Subsequent stages in frame 1 (e.g. Opaque, Highlight) hit the cached FrameBindingGroupUse directly.
    const uint64_t internCountAfterMiss = services.internCalls;
    const auto     r2                   = cache.Resolve(services, q1);
    ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(r2));
    EXPECT_EQ(std::get<FrameBindingGroupUse>(r2).group, use1.group);
    EXPECT_EQ(cache.GetStats().misses, 1u);
    EXPECT_EQ(cache.GetStats().hits, 1u);
    EXPECT_EQ(services.internCalls, internCountAfterMiss);

    const auto r3 = cache.Resolve(services, q1);
    ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(r3));
    EXPECT_EQ(std::get<FrameBindingGroupUse>(r3).group, use1.group);
    EXPECT_EQ(cache.GetStats().misses, 1u);
    EXPECT_EQ(cache.GetStats().hits, 2u);

    // Frame 2 with same deviceEpoch=1 and identical version key hits across frames while binding graph-2 handles.
    cache.BeginFrame(2u, 1u);
    services.activeGraphId = 2u;
    const std::array<std::pair<uint32_t, GraphImageHandle>, 4> f2Tex = {{
        {1u, GraphImageHandle{2u, 1u}},
        {2u, GraphImageHandle{2u, 2u}},
        {3u, GraphImageHandle{2u, 3u}},
        {4u, GraphImageHandle{2u, 4u}},
    }};
    const auto q2 = MakeFullPbrQuery(opaqueShader, inst, 2u, 10u, 20u, 0xCAFEull, f2Tex, samplers);

    const auto rFrame2 = cache.Resolve(services, q2);
    ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(rFrame2)) << std::get<FrameError>(rFrame2).message;
    const auto &useF2 = std::get<FrameBindingGroupUse>(rFrame2);
    ASSERT_NE(useF2.group, nullptr);
    EXPECT_EQ(cache.GetStats().misses, 1u);
    EXPECT_EQ(cache.GetStats().hits, 3u);
    ASSERT_EQ(useF2.group->GetData().buffers.size(), 1u);
    EXPECT_EQ(useF2.group->GetData().buffers[0].range.buffer.graph, 2u);
    ASSERT_EQ(useF2.group->GetData().images.size(), 4u);
    EXPECT_EQ(useF2.group->GetData().images[0].image.graph, 2u);

    FrameBindingGroups groupsF2{};
    groupsF2[2] = useF2;
    EXPECT_FALSE(ValidateBindingGroups(opaqueShader, groupsF2).has_value());
}

TEST(Stage3MaterialBindingCacheTest, InvalidatesOnVersionBumpsDeviceEpochChangeAndReset)
{
    Stage3FakeFrameGraphServices services;
    const ShaderHandle           shaderE1 = services.RegisterShader(MakeFullPbrSet2ProgramReflection(), 1u);
    const ShaderHandle           shaderE2 = services.RegisterShader(MakeFullPbrSet2ProgramReflection(), 2u);
    const MaterialInstanceResHandle inst{7u, 1u};

    const std::array<std::pair<uint32_t, GraphImageHandle>, 4> f1Tex = {{
        {1u, GraphImageHandle{1u, 1u}},
        {2u, GraphImageHandle{1u, 2u}},
        {3u, GraphImageHandle{1u, 3u}},
        {4u, GraphImageHandle{1u, 4u}},
    }};
    const std::array<std::pair<uint32_t, SamplerHandle>, 1> smpE1 = {{{5u, SamplerHandle{1u, 1u, 1u}}}};
    const std::array<std::pair<uint32_t, SamplerHandle>, 1> smpE2 = {{{5u, SamplerHandle{1u, 1u, 2u}}}};

    MaterialBindingCache cache;
    cache.BeginFrame(1u, 1u);

    auto q = MakeFullPbrQuery(shaderE1, inst, 1u, 1u, 1u, 100u, f1Tex, smpE1);
    ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(cache.Resolve(services, q)));
    EXPECT_EQ(cache.GetStats().misses, 1u);

    // Instance version bump invalidates.
    q.instanceVersion = 2u;
    ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(cache.Resolve(services, q)));
    EXPECT_EQ(cache.GetStats().misses, 2u);

    // Template version bump invalidates.
    q.templateVersion = 2u;
    ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(cache.Resolve(services, q)));
    EXPECT_EQ(cache.GetStats().misses, 3u);

    // Texture version hash bump invalidates.
    q.textureVersionHash = 200u;
    ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(cache.Resolve(services, q)));
    EXPECT_EQ(cache.GetStats().misses, 4u);

    // New device epoch clears cached entries immediately and misses on resolve.
    cache.BeginFrame(2u, 2u);
    EXPECT_EQ(cache.GetStats().cachedEntries, 0u);
    const std::array<std::pair<uint32_t, GraphImageHandle>, 4> f2Tex = {{
        {1u, GraphImageHandle{2u, 1u}},
        {2u, GraphImageHandle{2u, 2u}},
        {3u, GraphImageHandle{2u, 3u}},
        {4u, GraphImageHandle{2u, 4u}},
    }};
    auto qE2 = MakeFullPbrQuery(shaderE2, inst, 2u, 2u, 2u, 200u, f2Tex, smpE2);
    ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(cache.Resolve(services, qE2)));
    EXPECT_EQ(cache.GetStats().misses, 5u);
    EXPECT_EQ(cache.GetStats().cachedEntries, 1u);

    // Reset() clears all cached entries and stats and forces a fresh miss.
    const uint32_t internBeforeReset = services.internCalls;
    cache.Reset();
    EXPECT_EQ(cache.GetStats().cachedEntries, 0u);
    EXPECT_EQ(cache.GetStats().misses, 0u);
    cache.BeginFrame(2u, 2u);
    ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(cache.Resolve(services, qE2)));
    EXPECT_EQ(cache.GetStats().misses, 1u);
    EXPECT_EQ(cache.GetStats().cachedEntries, 1u);
    EXPECT_EQ(services.internCalls, internBeforeReset + 1u);
}

TEST(Stage3MaterialBindingCacheTest, FiltersActiveSet2SlotsAndHandlesBindlessZeroSetAndErrors)
{
    Stage3FakeFrameGraphServices services;
    const ShaderHandle           opaqueShader   = services.RegisterShader(MakeFullPbrSet2ProgramReflection(), 1u);
    const ShaderHandle           strippedShadow = services.RegisterShader(MakeStrippedShadowSet2ProgramReflection(), 1u);
    const ShaderHandle           zeroSet2Shader = services.RegisterShader(MakeZeroSet2ProgramReflection(), 1u);
    const MaterialInstanceResHandle inst{9u, 1u};

    const std::array<std::pair<uint32_t, GraphImageHandle>, 4> allTex = {{
        {1u, GraphImageHandle{1u, 1u}},
        {2u, GraphImageHandle{1u, 2u}},
        {3u, GraphImageHandle{1u, 3u}},
        {4u, GraphImageHandle{1u, 4u}},
    }};
    const std::array<std::pair<uint32_t, SamplerHandle>, 1> samplers = {{{5u, SamplerHandle{1u, 1u, 1u}}}};

    MaterialBindingCache cache;
    cache.BeginFrame(1u, 1u);

    // 1. Stripped Shadow/Motion shader receives full 6-slot query; cache filters strictly to active UBO + baseColorMap + sampler.
    const auto shadowQuery = MakeFullPbrQuery(strippedShadow, inst, 1u, 1u, 1u, 0x11ull, allTex, samplers);
    const auto shadowRes   = cache.Resolve(services, shadowQuery);
    ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(shadowRes)) << std::get<FrameError>(shadowRes).message;
    const auto &shadowUse = std::get<FrameBindingGroupUse>(shadowRes);
    ASSERT_NE(shadowUse.group, nullptr);
    const auto &shadowData = shadowUse.group->GetData();
    ASSERT_EQ(shadowData.buffers.size(), 1u);
    EXPECT_EQ(shadowData.buffers[0].binding, 0u);
    ASSERT_EQ(shadowData.images.size(), 1u);
    EXPECT_EQ(shadowData.images[0].binding, 1u);
    ASSERT_EQ(shadowData.samplers.size(), 1u);
    EXPECT_EQ(shadowData.samplers[0].binding, 5u);

    FrameBindingGroups shadowGroups{};
    shadowGroups[2] = shadowUse;
    EXPECT_FALSE(ValidateBindingGroups(strippedShadow, shadowGroups).has_value());

    // 2. Bindless material returns empty group cleanly and increments bindlessBypasses.
    auto bindlessQuery         = MakeFullPbrQuery(opaqueShader, inst, 1u, 1u, 1u, 0x11ull, allTex, samplers);
    bindlessQuery.usesBindless = true;
    const uint64_t missesBeforeBypass = cache.GetStats().misses;
    const auto     bindlessRes        = cache.Resolve(services, bindlessQuery);
    ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(bindlessRes));
    const auto &bindlessUse = std::get<FrameBindingGroupUse>(bindlessRes);
    EXPECT_EQ(bindlessUse.group, nullptr);
    EXPECT_TRUE(bindlessUse.bufferUses.empty());
    EXPECT_TRUE(bindlessUse.imageUses.empty());
    EXPECT_EQ(cache.GetStats().bindlessBypasses, 1u);
    EXPECT_EQ(cache.GetStats().misses, missesBeforeBypass);

    // 3. Zero-Set-2 shader (placeholderShader / depth-only Shadow) returns empty group cleanly and increments emptySetBypasses.
    const auto emptyQuery = MakeFullPbrQuery(zeroSet2Shader, inst, 1u, 1u, 1u, 0x11ull, allTex, samplers);
    const auto emptyRes   = cache.Resolve(services, emptyQuery);
    ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(emptyRes));
    EXPECT_EQ(std::get<FrameBindingGroupUse>(emptyRes).group, nullptr);
    EXPECT_EQ(cache.GetStats().emptySetBypasses, 1u);
    EXPECT_EQ(cache.GetStats().misses, missesBeforeBypass);

    // 4. Error branches: invalid shader, missing required active texture, invalid paramBuffer/size.
    auto badShader   = shadowQuery;
    badShader.shader = ShaderHandle{};
    EXPECT_TRUE(std::holds_alternative<FrameError>(cache.Resolve(services, badShader)));

    const std::array<std::pair<uint32_t, GraphImageHandle>, 1> partialTex = {{{1u, GraphImageHandle{1u, 1u}}}};
    const auto missingTexQuery = MakeFullPbrQuery(opaqueShader, inst, 1u, 1u, 1u, 0x11ull, partialTex, samplers);
    EXPECT_TRUE(std::holds_alternative<FrameError>(cache.Resolve(services, missingTexQuery)));

    auto zeroParamSize      = shadowQuery;
    zeroParamSize.paramSize = 0u;
    zeroParamSize.instanceVersion = 99u;
    EXPECT_TRUE(std::holds_alternative<FrameError>(cache.Resolve(services, zeroParamSize)));
}

TEST(Stage3SceneDynamicBatchUploaderTest, AppendDedupFlushAndActiveSet3GroupConstruction)
{
    Stage3FakeFrameGraphServices services;
    const ShaderHandle           staticShader       = services.RegisterShader(MakeSet3Reflection(false, false, false, false), 1u);
    const ShaderHandle           skinnedShader      = services.RegisterShader(MakeSet3Reflection(true, false, false, false), 1u);
    const ShaderHandle           skinnedMotion      = services.RegisterShader(MakeSet3Reflection(true, true, false, false), 1u);
    const ShaderHandle           instancedShader    = services.RegisterShader(MakeSet3Reflection(false, false, true, false), 1u);
    const ShaderHandle           instancedMotion    = services.RegisterShader(MakeSet3Reflection(false, false, true, true), 1u);
    const ShaderHandle           noSet3Shader       = services.RegisterShader(ShaderReflection{}, 1u);

    SceneDynamicBatchUploader uploader;
    uploader.BeginFrame(1u);

    // Empty frame flushes cleanly with zero uploads.
    {
        const auto emptyRes = uploader.Flush(services);
        ASSERT_TRUE(std::holds_alternative<SceneDynamicBatchUploadResult>(emptyRes)) << std::get<FrameError>(emptyRes).message;
        const auto &empty = std::get<SceneDynamicBatchUploadResult>(emptyRes);
        EXPECT_EQ(empty.objectCount, 0u);
        EXPECT_EQ(empty.uniqueSkinUploads, 0u);
        EXPECT_EQ(empty.uniqueInstanceUploads, 0u);
    }

    uploader.BeginFrame(1u);
    services.uploads.clear();

    // Null and empty skinning/instance inputs are rejected explicitly with FrameError.
    EXPECT_TRUE(std::holds_alternative<FrameError>(uploader.AppendSkinning(nullptr, false)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(uploader.AppendSkinning(nullptr, true)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(uploader.AppendSkinning(std::make_shared<RenderSkinningData>(), false)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(uploader.AppendInstances(nullptr, false)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(uploader.AppendInstances(nullptr, true)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(uploader.AppendInstances(std::make_shared<RenderInstanceData>(), false)));

    // Append 3 objects and verify contiguous 0-based objectIndex.
    SceneObjectGpuData obj0{};
    obj0.entityId            = 10u;
    obj0.flags               = kDrawPushFlagReceiveShadow;
    obj0.materialParamOffset = 0u;
    obj0.world.v[12]         = 1.5f;

    SceneObjectGpuData obj1{};
    obj1.entityId            = 20u;
    obj1.flags               = kDrawPushFlagSkinned;
    obj1.materialParamOffset = 256u;
    obj1.world.v[12]         = -2.0f;

    SceneObjectGpuData obj2{};
    obj2.entityId            = 30u;
    obj2.flags               = kDrawPushFlagInstanced;
    obj2.materialParamOffset = 512u;
    obj2.world.v[12]         = 4.0f;

    EXPECT_EQ(uploader.AppendObject(obj0), 0u);
    EXPECT_EQ(uploader.AppendObject(obj1), 1u);
    EXPECT_EQ(uploader.AppendObject(obj2), 2u);

    // Deduplicate identical current skinning/instance shared_ptrs (4 appends -> 2 unique uploads each).
    const auto skinA     = MakeSkinData(4u, 1.0f);
    const auto skinB     = MakeSkinData(6u, 2.0f);
    const auto instA     = MakeInstanceData(3u, 2.0f);
    const auto instB     = MakeInstanceData(2u, 5.0f);

    const auto skinAOff1 = uploader.AppendSkinning(skinA, false);
    const auto skinAOff2 = uploader.AppendSkinning(skinA, false);
    const auto skinBOff1 = uploader.AppendSkinning(skinB, false);
    const auto skinBOff2 = uploader.AppendSkinning(skinB, false);
    ASSERT_TRUE(std::holds_alternative<uint32_t>(skinAOff1));
    ASSERT_TRUE(std::holds_alternative<uint32_t>(skinAOff2));
    ASSERT_TRUE(std::holds_alternative<uint32_t>(skinBOff1));
    ASSERT_TRUE(std::holds_alternative<uint32_t>(skinBOff2));
    EXPECT_EQ(std::get<uint32_t>(skinAOff1), std::get<uint32_t>(skinAOff2));
    EXPECT_EQ(std::get<uint32_t>(skinBOff1), std::get<uint32_t>(skinBOff2));
    EXPECT_GT(std::get<uint32_t>(skinBOff1), std::get<uint32_t>(skinAOff1));

    const auto instAOff1 = uploader.AppendInstances(instA, false);
    const auto instAOff2 = uploader.AppendInstances(instA, false);
    const auto instBOff1 = uploader.AppendInstances(instB, false);
    const auto instBOff2 = uploader.AppendInstances(instB, false);
    ASSERT_TRUE(std::holds_alternative<uint32_t>(instAOff1));
    ASSERT_TRUE(std::holds_alternative<uint32_t>(instAOff2));
    ASSERT_TRUE(std::holds_alternative<uint32_t>(instBOff1));
    ASSERT_TRUE(std::holds_alternative<uint32_t>(instBOff2));
    EXPECT_EQ(std::get<uint32_t>(instAOff1), std::get<uint32_t>(instAOff2));
    EXPECT_EQ(std::get<uint32_t>(instBOff1), std::get<uint32_t>(instBOff2));
    EXPECT_GT(std::get<uint32_t>(instBOff1), std::get<uint32_t>(instAOff1));

    const auto currentFlushRes = uploader.Flush(services);
    ASSERT_TRUE(std::holds_alternative<SceneDynamicBatchUploadResult>(currentFlushRes))
        << std::get<FrameError>(currentFlushRes).message;
    const auto &curUploaded = std::get<SceneDynamicBatchUploadResult>(currentFlushRes);
    EXPECT_EQ(curUploaded.objectCount, 3u);
    EXPECT_EQ(curUploaded.objectsRange.size, 3u * sizeof(SceneObjectGpuData));
    EXPECT_EQ(curUploaded.uniqueSkinUploads, 2u);
    EXPECT_EQ(curUploaded.uniqueInstanceUploads, 2u);
    EXPECT_GT(curUploaded.skinningRange.size, 0u);
    EXPECT_GT(curUploaded.instancesRange.size, 0u);

    // Frame 2: test combined current + previous skinning/instance streams for Motion shaders.
    uploader.BeginFrame(2u);
    services.activeGraphId = 2u;
    services.uploads.clear();
    EXPECT_EQ(uploader.AppendObject(obj0), 0u);
    EXPECT_EQ(uploader.AppendObject(obj1), 1u);
    EXPECT_EQ(uploader.AppendObject(obj2), 2u);

    const auto prevSkinA = MakeSkinData(4u, 0.5f);
    const auto prevInstA = MakeInstanceData(3u, 1.5f);

    ASSERT_TRUE(std::holds_alternative<uint32_t>(uploader.AppendSkinning(skinA, false)));
    const auto prevSkinOff1 = uploader.AppendSkinning(prevSkinA, true);
    const auto prevSkinOff2 = uploader.AppendSkinning(prevSkinA, true);
    ASSERT_TRUE(std::holds_alternative<uint32_t>(prevSkinOff1));
    ASSERT_TRUE(std::holds_alternative<uint32_t>(prevSkinOff2));
    EXPECT_EQ(std::get<uint32_t>(prevSkinOff1), std::get<uint32_t>(prevSkinOff2));

    ASSERT_TRUE(std::holds_alternative<uint32_t>(uploader.AppendInstances(instA, false)));
    const auto prevInstOff1 = uploader.AppendInstances(prevInstA, true);
    const auto prevInstOff2 = uploader.AppendInstances(prevInstA, true);
    ASSERT_TRUE(std::holds_alternative<uint32_t>(prevInstOff1));
    ASSERT_TRUE(std::holds_alternative<uint32_t>(prevInstOff2));
    EXPECT_EQ(std::get<uint32_t>(prevInstOff1), std::get<uint32_t>(prevInstOff2));

    // Flush uploads once per stream via FrameGraphServices::Upload with STORAGE usage.
    const auto flushRes = uploader.Flush(services);
    ASSERT_TRUE(std::holds_alternative<SceneDynamicBatchUploadResult>(flushRes)) << std::get<FrameError>(flushRes).message;
    const auto &uploaded = std::get<SceneDynamicBatchUploadResult>(flushRes);
    EXPECT_EQ(uploaded.objectCount, 3u);
    EXPECT_EQ(uploaded.objectsRange.size, 3u * sizeof(SceneObjectGpuData));
    EXPECT_GE(uploaded.uniqueSkinUploads, 1u);
    EXPECT_GE(uploaded.uniqueInstanceUploads, 1u);
    EXPECT_GT(uploaded.skinningRange.size, 0u);
    EXPECT_GT(uploaded.prevSkinningRange.size, 0u);
    EXPECT_GT(uploaded.instancesRange.size, 0u);
    EXPECT_GT(uploaded.prevInstancesRange.size, 0u);

    for (const auto &rec : services.uploads) {
        EXPECT_TRUE(rec.usage.TestBit(BufferUsageFlagBit::STORAGE));
    }

    // Verify exact SceneObjectGpuData payload in uploaded object buffer.
    const auto objUploadIt = std::ranges::find_if(services.uploads, [&](const RecordedUpload &u) {
        return u.range.buffer == uploaded.objectsRange.buffer;
    });
    ASSERT_NE(objUploadIt, services.uploads.end());
    ASSERT_EQ(objUploadIt->bytes.size(), 3u * sizeof(SceneObjectGpuData));
    SceneObjectGpuData decodedObj2{};
    std::memcpy(&decodedObj2, objUploadIt->bytes.data() + 2u * sizeof(SceneObjectGpuData), sizeof(SceneObjectGpuData));
    EXPECT_EQ(decodedObj2.entityId, 30u);
    EXPECT_EQ(decodedObj2.materialParamOffset, 512u);
    EXPECT_FLOAT_EQ(decodedObj2.world.v[12], 4.0f);

    // BuildSet3Group binds ONLY the active Set-3 SSBO slots declared by each shader.
    const auto checkSet3Bindings = [&](ShaderHandle shader, std::vector<uint32_t> expectedBindings, const char *label) {
        const auto res = uploader.BuildSet3Group(services, shader, uploaded);
        ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(res)) << label << ": " << std::get<FrameError>(res).message;
        const auto &use = std::get<FrameBindingGroupUse>(res);
        if (expectedBindings.empty()) {
            EXPECT_EQ(use.group, nullptr) << label;
            return;
        }
        ASSERT_NE(use.group, nullptr) << label;
        const auto &buffers = use.group->GetData().buffers;
        ASSERT_EQ(buffers.size(), expectedBindings.size()) << label;
        std::vector<uint32_t> actualBindings;
        for (const auto &b : buffers) {
            actualBindings.push_back(b.binding);
        }
        std::ranges::sort(actualBindings);
        std::ranges::sort(expectedBindings);
        EXPECT_EQ(actualBindings, expectedBindings) << label;
        FrameBindingGroups groups{};
        groups[3] = use;
        EXPECT_FALSE(ValidateBindingGroups(shader, groups).has_value()) << label;
    };

    checkSet3Bindings(staticShader, {0u}, "static");
    checkSet3Bindings(skinnedShader, {0u, 3u}, "skinned");
    checkSet3Bindings(skinnedMotion, {0u, 3u, 5u}, "skinnedMotion");
    checkSet3Bindings(instancedShader, {0u, 2u}, "instanced");
    checkSet3Bindings(instancedMotion, {0u, 2u, 6u}, "instancedMotion");
    checkSet3Bindings(noSet3Shader, {}, "noSet3");

    // Error branches: invalid shader, missing skinning range when required, and Upload failure.
    EXPECT_TRUE(std::holds_alternative<FrameError>(uploader.BuildSet3Group(services, ShaderHandle{}, uploaded)));
    SceneDynamicBatchUploadResult missingSkin = uploaded;
    missingSkin.skinningRange                 = {};
    EXPECT_TRUE(std::holds_alternative<FrameError>(uploader.BuildSet3Group(services, skinnedShader, missingSkin)));

    uploader.Reset();
    EXPECT_EQ(uploader.AppendObject(obj0), 0u);
    services.failUploads = true;
    EXPECT_TRUE(std::holds_alternative<FrameError>(uploader.Flush(services)));
}

TEST(Stage3BuiltinShaderSet3Test, AllBuiltinSceneShadersUseSet3ObjectSsbo16BytePushConstantsAndAndroidVulkan11Budgets)
{
    const auto files = TestShaderSources();
    ASSERT_NE(files, nullptr);
    ShaderCompilerSlang compiler;

    struct BuiltinShaderSpec {
        const char *path;
        const char *fsEntry;
        bool        supportsSkinned;
        bool        supportsInstanced;
    };

    const std::array<BuiltinShaderSpec, 9> specs = {{
        {"aurora/materials/Lit.slang", "FSMain", true, true},
        {"aurora/materials/LitPbr.slang", "FSMain", true, true},
        {"aurora/materials/Unlit.slang", "FSMain", true, true},
        {"aurora/materials/BuildingFacade.slang", "FSMain", false, true},
        {"aurora/materials/Transparent.slang", "FSTransparent", true, true},
        {"aurora/materials/Water.slang", "FSMain", false, false},
        {"aurora/materials/Shadow.slang", "FSMain", true, true},
        {"aurora/materials/Motion.slang", "FSMain", true, true},
        {"aurora/pipeline/SelectionMask.slang", "FSMain", true, true},
    }};

    const auto isLegacyName = [](std::string_view name) {
        return name == "gSceneBatch" || name == "gSceneSurface" || name == "gMotionBatch";
    };

    const auto isStorageBuffer = [](const ShaderResource &r) {
        return r.type == ShaderResourceType::STORAGE_BUFFER || r.type == ShaderResourceType::STORAGE_BUFFER_DYNAMIC;
    };

    for (const auto &spec : specs) {
        std::string source;
        ASSERT_TRUE(files->ReadFile(spec.path, source)) << spec.path;

        std::vector<int> modes = {0}; // 0=static, 1=SKINNED, 2=INSTANCED
        if (spec.supportsSkinned) {
            modes.push_back(1);
        }
        if (spec.supportsInstanced) {
            modes.push_back(2);
        }

        for (const int mode : modes) {
            SCOPED_TRACE(spec.path);
            SCOPED_TRACE(mode);

            ShaderVariant variant;
            if (mode == 1) {
                variant.entries.push_back({Name("SKINNED"), 1u});
            } else if (mode == 2) {
                variant.entries.push_back({Name("INSTANCED"), 1u});
            }

            ShaderCompileDesc vsDesc;
            vsDesc.sourcePath = spec.path;
            vsDesc.source     = source;
            vsDesc.entry      = "VSMain";
            vsDesc.stage      = ShaderStageFlagBit::VS;
            vsDesc.target     = ShaderTarget::SPIRV;
            vsDesc.fileSystem = files.get();
            vsDesc.variant    = variant.entries.empty() ? nullptr : &variant;

            ShaderCompileResult vsRes;
            ASSERT_TRUE(compiler.Compile(vsDesc, vsRes)) << spec.path << " VS failed: " << vsRes.errorInfo;

            ShaderCompileDesc fsDesc = vsDesc;
            fsDesc.entry             = spec.fsEntry;
            fsDesc.stage             = ShaderStageFlagBit::FS;

            ShaderCompileResult fsRes;
            ASSERT_TRUE(compiler.Compile(fsDesc, fsRes)) << spec.path << " FS failed: " << fsRes.errorInfo;

            // Android Vulkan 1.1 per-stage limits: VS SSBOs <= 4, FS SSBOs <= 4, FS sampled images <= 16.
            const size_t vsStorageBuffers = static_cast<size_t>(std::ranges::count_if(vsRes.reflection.resources, isStorageBuffer));
            const size_t fsStorageBuffers = static_cast<size_t>(std::ranges::count_if(fsRes.reflection.resources, isStorageBuffer));
            const size_t fsSampledImages  = static_cast<size_t>(std::ranges::count_if(
                fsRes.reflection.resources, [](const ShaderResource &r) { return r.type == ShaderResourceType::SAMPLED_IMAGE; }));
            EXPECT_LE(vsStorageBuffers, 4u) << spec.path << " VS exceeds Vulkan 1.1 SSBO budget";
            EXPECT_LE(fsStorageBuffers, 4u) << spec.path << " FS exceeds Vulkan 1.1 SSBO budget";
            EXPECT_LE(fsSampledImages, 16u) << spec.path << " FS exceeds Vulkan 1.1 sampled-image budget";

            ShaderReflection merged;
            std::string      mergeErr;
            ASSERT_TRUE(MergeShaderReflections(vsRes.reflection, merged, mergeErr)) << mergeErr;
            ASSERT_TRUE(MergeShaderReflections(fsRes.reflection, merged, mergeErr)) << mergeErr;

            // Set-3 binding 0 must be gSceneObjects (STORAGE_BUFFER); legacy UBOs must be absent.
            const auto sceneObjectsIt = std::ranges::find_if(merged.resources, [](const ShaderResource &r) {
                return r.set == 3u && r.binding == 0u;
            });
            ASSERT_NE(sceneObjectsIt, merged.resources.end()) << spec.path << " missing Set-3 binding 0 gSceneObjects";
            EXPECT_EQ(sceneObjectsIt->name, "gSceneObjects") << spec.path;
            EXPECT_EQ(sceneObjectsIt->type, ShaderResourceType::STORAGE_BUFFER) << spec.path;

            for (const auto &res : merged.resources) {
                EXPECT_FALSE(isLegacyName(res.name)) << spec.path << " still uses legacy resource " << res.name;
            }
            for (const auto &decl : merged.declarations) {
                EXPECT_FALSE(isLegacyName(decl.name)) << spec.path << " still declares legacy resource " << decl.name;
            }
            for (const auto &blk : merged.blocks) {
                EXPECT_FALSE(isLegacyName(blk.name)) << spec.path << " still uses legacy block " << blk.name;
            }
            for (const auto &blk : merged.declaredBlocks) {
                EXPECT_FALSE(isLegacyName(blk.name)) << spec.path << " still declares legacy block " << blk.name;
            }

            // 16-byte SceneDrawPushConstants range must be declared.
            const bool has16BytePush = std::ranges::any_of(merged.pushConstants, [](const PushConstantRange &range) {
                return range.offset == 0u && range.size == sizeof(SceneDrawPushConstants);
            });
            EXPECT_TRUE(has16BytePush) << spec.path << " missing 16-byte SceneDrawPushConstants range";

            // Skinning and instancing SSBOs remain mutually exclusive.
            const bool hasSkinSsbo = std::ranges::any_of(merged.resources, [](const ShaderResource &r) {
                return r.set == 3u && r.binding == 3u && r.type == ShaderResourceType::STORAGE_BUFFER;
            });
            const bool hasInstSsbo = std::ranges::any_of(merged.resources, [](const ShaderResource &r) {
                return r.set == 3u && r.binding == 2u && r.type == ShaderResourceType::STORAGE_BUFFER;
            });
            EXPECT_EQ(hasSkinSsbo, mode == 1) << spec.path;
            EXPECT_EQ(hasInstSsbo, mode == 2) << spec.path;

            // Every built-in shader produces a valid MaterialSet2Layout.
            MaterialSet2Layout set2;
            std::string        layoutErr;
            EXPECT_TRUE(BuildMaterialSet2Layout(merged, set2, layoutErr)) << spec.path << ": " << layoutErr;
        }
    }

#if defined(_WIN32)
    // Verify DXIL cross-compilation also preserves Set-3 gSceneObjects and 16-byte push constant register.
    for (const char *dxPath : {"aurora/materials/LitPbr.slang", "aurora/materials/Motion.slang", "aurora/materials/Shadow.slang",
                               "aurora/pipeline/SelectionMask.slang"}) {
        SCOPED_TRACE(dxPath);
        std::string source;
        ASSERT_TRUE(files->ReadFile(dxPath, source));
        ShaderCompileDesc desc;
        desc.sourcePath = dxPath;
        desc.source     = source;
        desc.entry      = "VSMain";
        desc.stage      = ShaderStageFlagBit::VS;
        desc.target     = ShaderTarget::DXIL;
        desc.fileSystem = files.get();
        ShaderCompileResult res;
        ASSERT_TRUE(compiler.Compile(desc, res)) << dxPath << " DXIL VS failed: " << res.errorInfo;
        const bool hasObjects = std::ranges::any_of(res.reflection.resources, [](const ShaderResource &r) {
            return r.set == 3u && r.binding == 0u && r.name == "gSceneObjects" && r.type == ShaderResourceType::STORAGE_BUFFER;
        });
        EXPECT_TRUE(hasObjects) << dxPath;
        const bool hasPush = std::ranges::any_of(res.reflection.pushConstants, [](const PushConstantRange &range) {
            return range.offset == 0u && range.size == sizeof(SceneDrawPushConstants);
        });
        EXPECT_TRUE(hasPush) << dxPath;
    }
#endif
}
