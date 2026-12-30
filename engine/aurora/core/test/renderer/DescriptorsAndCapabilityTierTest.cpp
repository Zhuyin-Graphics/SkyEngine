#include <aurora/backend/BackendTypes.h>
#include <aurora/backend/BindlessTypes.h>
#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/rdg/FrameBindings.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/rhi/Core.h>
#include <aurora/rhi/Device.h>
#include <aurora/rhi/Instance.h>
#include <aurora/rhi/ShaderArtifact.h>
#include <aurora/rhi/ShaderReflection.h>
#include <aurora/rhi/VulkanConfig.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <common/MockRenderBackend.h>
#include <core/platform/Platform.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

using namespace sky::aurora;
using namespace std::chrono_literals;

namespace {

    constexpr const char *kBlindShaderPrologue = R"(
[__AttributeUsage(_AttributeTargets.Var)]
struct AuroraResourceAttribute { int logicalSet; int logicalBinding; string owner; };
[__AttributeUsage(_AttributeTargets.Var)]
struct AuroraFieldAttribute { string path; };
#if AURORA_TARGET_DXIL
#define BLIND_REG(reg, sp) : register(reg, sp)
#else
#define BLIND_REG(reg, sp)
#endif
)";

    constexpr const char *kSolidQuadSource = R"(
float4 VSMain(uint i : SV_VertexID) : SV_Position {
    float2 positions[3] = {float2(-1.0, -1.0), float2(-1.0, 3.0), float2(3.0, -1.0)};
    return float4(positions[i], 0.5, 1.0);
}
float4 PSMain() : SV_Target {
    return float4(0.25, 0.5, 0.75, 1.0);
}
)";

    constexpr const char *kComputeAddSource = R"(
[AuroraResource(0,0,"blind/compute-add")] [[vk::binding(0,0)]] StructuredBuffer<uint> gA BLIND_REG(t0, space0);
[AuroraResource(0,1,"blind/compute-add")] [[vk::binding(1,0)]] StructuredBuffer<uint> gB BLIND_REG(t1, space0);
[AuroraResource(0,2,"blind/compute-add")] [[vk::binding(2,0)]] RWStructuredBuffer<uint> gOut BLIND_REG(u2, space0);
[numthreads(1,1,1)]
void CSMain(uint3 id : SV_DispatchThreadID) {
    gOut[id.x] = gA[id.x] + gB[id.x];
}
)";

    constexpr const char *kMaterialTexSource = R"(
struct MaterialParams {
    [AuroraField("tint")] float4 tint;
};
[AuroraResource(0,0,"blind/bgcache")] [[vk::binding(0,0)]] ConstantBuffer<MaterialParams> gMat BLIND_REG(b0, space0);
[AuroraResource(0,1,"blind/bgcache")] [[vk::binding(1,0)]] Texture2D<float4> gTex BLIND_REG(t1, space0);
[AuroraResource(0,2,"blind/bgcache")] [[vk::binding(2,0)]] SamplerState gSmp BLIND_REG(s2, space0);
float4 VSMain(uint i : SV_VertexID) : SV_Position {
    float2 positions[3] = {float2(-1.0, -1.0), float2(-1.0, 3.0), float2(3.0, -1.0)};
    return float4(positions[i], 0.0, 1.0);
}
float4 PSMain() : SV_Target {
    return gTex.Sample(gSmp, float2(0.5, 0.5)) * gMat.tint;
}
)";

    constexpr const char *kFourSamplerLruSource = R"(
struct LruParams {
    [AuroraField("tint")] float4 tint;
};
[AuroraResource(0,0,"blind/lru")] [[vk::binding(0,0)]] ConstantBuffer<LruParams> gParams BLIND_REG(b0, space0);
[AuroraResource(0,1,"blind/lru")] [[vk::binding(1,0)]] Texture2D<float4> gTex BLIND_REG(t1, space0);
[AuroraResource(0,2,"blind/lru")] [[vk::binding(2,0)]] SamplerState gSmp0 BLIND_REG(s2, space0);
[AuroraResource(0,3,"blind/lru")] [[vk::binding(3,0)]] SamplerState gSmp1 BLIND_REG(s3, space0);
[AuroraResource(0,4,"blind/lru")] [[vk::binding(4,0)]] SamplerState gSmp2 BLIND_REG(s4, space0);
[AuroraResource(0,5,"blind/lru")] [[vk::binding(5,0)]] SamplerState gSmp3 BLIND_REG(s5, space0);
float4 VSMain(uint i : SV_VertexID) : SV_Position {
    float2 positions[3] = {float2(-1.0, -1.0), float2(-1.0, 3.0), float2(3.0, -1.0)};
    return float4(positions[i], 0.0, 1.0);
}
float4 PSMain() : SV_Target {
    float4 c0 = gTex.Sample(gSmp0, float2(0.5, 0.5));
    float4 c1 = gTex.Sample(gSmp1, float2(0.5, 0.5));
    float4 c2 = gTex.Sample(gSmp2, float2(0.5, 0.5));
    float4 c3 = gTex.Sample(gSmp3, float2(0.5, 0.5));
    return (c0 + c1 + c2 + c3) * 0.25 * gParams.tint;
}
)";

    constexpr const char *kTbdrDepthInputSource = R"(
[AuroraResource(0,0,"blind/tbdr")] [[vk::binding(0,0)]] [[vk::input_attachment_index(0)]] SubpassInput<float4> gAlbedo;
[AuroraResource(0,1,"blind/tbdr")] [[vk::binding(1,0)]] [[vk::input_attachment_index(1)]] SubpassInput<float4> gDepth;
float4 VSMain(uint i : SV_VertexID) : SV_Position {
    float2 positions[3] = {float2(-1.0, -1.0), float2(-1.0, 3.0), float2(3.0, -1.0)};
    return float4(positions[i], 0.0, 1.0);
}
float4 PSMain() : SV_Target0 {
    float4 albedo = gAlbedo.SubpassLoad();
    float  depth  = gDepth.SubpassLoad().x;
    return float4(albedo.r, albedo.g, depth, 1.0);
}
)";

    Image::Descriptor ToImageDescriptor(const BackendImageDesc &desc) noexcept
    {
        Image::Descriptor out{};
        out.imageType   = desc.imageType;
        out.format      = desc.format;
        out.extent      = desc.extent;
        out.mipLevels   = desc.mipLevels;
        out.arrayLayers = desc.arrayLayers;
        out.samples     = desc.samples;
        out.usage       = desc.usage;
        out.viewUsage   = desc.viewUsage;
        out.memory      = desc.memory;
        return out;
    }

    ShaderTarget TargetForApi(API api) noexcept
    {
        if (api == API::DX12) {
            return ShaderTarget::DXIL;
        }
        if (api == API::METAL) {
            return ShaderTarget::MSL;
        }
        return ShaderTarget::SPIRV;
    }

    struct ShaderCacheKey {
        ShaderTarget       target = ShaderTarget::SPIRV;
        ShaderStageFlagBit stage  = ShaderStageFlagBit::VS;
        std::string        entry;
        std::string        source;
        bool               operator==(const ShaderCacheKey &) const = default;
    };

    struct ShaderCacheKeyHash {
        size_t operator()(const ShaderCacheKey &k) const noexcept
        {
            size_t h = std::hash<uint32_t>{}(static_cast<uint32_t>(k.target));
            h ^= std::hash<uint32_t>{}(static_cast<uint32_t>(k.stage)) + 0x9e3779b9u + (h << 6) + (h >> 2);
            h ^= std::hash<std::string>{}(k.entry) + 0x9e3779b9u + (h << 6) + (h >> 2);
            h ^= std::hash<std::string>{}(k.source) + 0x9e3779b9u + (h << 6) + (h >> 2);
            return h;
        }
    };

    ShaderStageArtifactPtr CompileStageCached(API api, const std::string &source, ShaderStageFlagBit stage, const char *entry)
    {
        static std::mutex                                                                mutex;
        static std::unordered_map<ShaderCacheKey, ShaderStageArtifactPtr, ShaderCacheKeyHash> cache;

        const auto        target = TargetForApi(api);
        const std::string full   = std::string(kBlindShaderPrologue) + source;
        ShaderCacheKey    key{target, stage, entry, full};
        {
            std::lock_guard lock(mutex);
            if (const auto it = cache.find(key); it != cache.end()) {
                return it->second;
            }
        }

        ShaderCompilerSlang compiler;
        ShaderCompileDesc   desc{};
        desc.source = full;
        desc.entry  = entry;
        desc.stage  = stage;
        desc.target = target;
        ShaderCompileResult result;
        if (!compiler.Compile(desc, result)) {
            ADD_FAILURE() << "ShaderCompilerSlang failed for " << entry << ": " << result.errorInfo;
            return {};
        }

        auto            artifact = std::make_shared<const ShaderStageArtifact>(std::move(result));
        std::lock_guard lock(mutex);
        auto [it, inserted] = cache.emplace(std::move(key), artifact);
        return it->second;
    }

    ShaderHandle CreateNativeRasterShader(IRenderBackend &backend, const std::string &source, const char *vs = "VSMain", const char *ps = "PSMain")
    {
        const auto vsArt = CompileStageCached(backend.GetAPI(), source, ShaderStageFlagBit::VS, vs);
        const auto psArt = CompileStageCached(backend.GetAPI(), source, ShaderStageFlagBit::FS, ps);
        if (!vsArt || !psArt) {
            return {};
        }
        ShaderReflection merged;
        merged.vertexInputs = vsArt->reflection.vertexInputs;
        std::string err;
        if (!MergeShaderReflections(vsArt->reflection, merged, err) || !MergeShaderReflections(psArt->reflection, merged, err)) {
            ADD_FAILURE() << "MergeShaderReflections failed: " << err;
            return {};
        }
        BackendShaderDesc desc{};
        desc.stages.push_back(vsArt);
        desc.stages.push_back(psArt);
        desc.reflection = std::move(merged);
        desc.debugName  = ps;
        const auto res  = backend.CreateShader(desc);
        EXPECT_TRUE(std::holds_alternative<ShaderHandle>(res))
            << (std::holds_alternative<FrameError>(res) ? std::get<FrameError>(res).message : "unknown");
        return std::holds_alternative<ShaderHandle>(res) ? std::get<ShaderHandle>(res) : ShaderHandle{};
    }

    ShaderHandle CreateNativeComputeShader(IRenderBackend &backend, const std::string &source, const char *entry = "CSMain")
    {
        const auto csArt = CompileStageCached(backend.GetAPI(), source, ShaderStageFlagBit::CS, entry);
        if (!csArt) {
            return {};
        }
        ShaderReflection merged;
        std::string      err;
        if (!MergeShaderReflections(csArt->reflection, merged, err)) {
            ADD_FAILURE() << "MergeShaderReflections(CS) failed: " << err;
            return {};
        }
        BackendShaderDesc desc{};
        desc.stages.push_back(csArt);
        desc.reflection = std::move(merged);
        desc.debugName  = entry;
        const auto res  = backend.CreateShader(desc);
        EXPECT_TRUE(std::holds_alternative<ShaderHandle>(res))
            << (std::holds_alternative<FrameError>(res) ? std::get<FrameError>(res).message : "unknown");
        return std::holds_alternative<ShaderHandle>(res) ? std::get<ShaderHandle>(res) : ShaderHandle{};
    }

    std::unique_ptr<IFrameContext> CreateTestContext(IRenderBackend &backend, uint32_t inflightFrames = 2u)
    {
        FrameContextInit init{};
        init.inflightFrames = inflightFrames;
        auto res            = backend.CreateFrameContext(init);
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(res));
        if (!std::holds_alternative<std::unique_ptr<IFrameContext>>(res)) {
            return nullptr;
        }
        return std::move(std::get<std::unique_ptr<IFrameContext>>(res));
    }

    bool WaitUploadComplete(const IRenderBackend &backend, SyncPoint pt, std::chrono::milliseconds timeout = 5000ms)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            const UploadStatus s = backend.QueryUpload(pt);
            if (s == UploadStatus::COMPLETE) {
                return true;
            }
            if (s == UploadStatus::FAILED) {
                return false;
            }
            std::this_thread::yield();
        }
        return backend.QueryUpload(pt) == UploadStatus::COMPLETE;
    }

    bool UploadBufferBytes(IRenderBackend &backend, BufferHandle dst, std::span<const uint8_t> bytes)
    {
        const auto stgRes = backend.AcquireUploadStaging(bytes.size(), 256u);
        if (!std::holds_alternative<UploadStaging>(stgRes)) {
            return false;
        }
        const auto stg = std::get<UploadStaging>(stgRes);
        std::memcpy(stg.cpuPtr, bytes.data(), bytes.size());
        UploadCommand cmd{};
        cmd.kind         = UploadCommandKind::BUFFER;
        cmd.stagingToken = stg.token;
        cmd.byteSize     = bytes.size();
        cmd.dstBuffer    = dst;
        const std::array<UploadCommand, 1> span{cmd};
        const auto                         ptRes = backend.SubmitUploads(span, QueueClass::TRANSFER);
        if (!std::holds_alternative<SyncPoint>(ptRes)) {
            (void)backend.ReleaseUploadStaging(stg.token);
            return false;
        }
        return WaitUploadComplete(backend, std::get<SyncPoint>(ptRes));
    }

    bool UploadImageBytes(IRenderBackend &backend, ImageHandle dst, Extent3D extent, std::span<const uint8_t> bytes)
    {
        const auto stgRes = backend.AcquireUploadStaging(bytes.size(), 256u);
        if (!std::holds_alternative<UploadStaging>(stgRes)) {
            return false;
        }
        const auto stg = std::get<UploadStaging>(stgRes);
        std::memcpy(stg.cpuPtr, bytes.data(), bytes.size());
        UploadCommand cmd{};
        cmd.kind             = UploadCommandKind::IMAGE;
        cmd.stagingToken     = stg.token;
        cmd.byteSize         = bytes.size();
        cmd.dstImage         = dst;
        cmd.imageExtent      = extent;
        cmd.preserveContents = false;
        const std::array<UploadCommand, 1> span{cmd};
        const auto                         ptRes = backend.SubmitUploads(span, QueueClass::TRANSFER);
        if (!std::holds_alternative<SyncPoint>(ptRes)) {
            (void)backend.ReleaseUploadStaging(stg.token);
            return false;
        }
        return WaitUploadComplete(backend, std::get<SyncPoint>(ptRes));
    }

    FrameCompletion RunFrameAndWait(IFrameContext                                &ctx,
                                    const std::shared_ptr<const FrozenFrameGraph> &graph,
                                    std::span<const ReadbackRequest>               readbacks = {})
    {
        const auto slotRes = ctx.BeginSlot();
        EXPECT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
        if (!std::holds_alternative<BackendFrameSlot>(slotRes)) {
            return {};
        }
        const auto slot = std::get<BackendFrameSlot>(slotRes);

        auto compRes = ctx.Compile(slot, graph);
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compRes))
            << (std::holds_alternative<FrameError>(compRes) ? std::get<FrameError>(compRes).message : "no-work");
        if (!std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compRes)) {
            (void)ctx.Discard(slot);
            return {};
        }
        auto       compiled = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compRes));
        const auto dispRes  = ctx.Dispatch(compiled, nullptr);
        EXPECT_TRUE(std::holds_alternative<EncodingTicket>(dispRes));
        if (!std::holds_alternative<EncodingTicket>(dispRes)) {
            compiled.reset();
            (void)ctx.Discard(slot);
            return {};
        }
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        auto       collRes  = ctx.TryCollect(std::get<EncodingTicket>(dispRes));
        while (std::holds_alternative<FramePending>(collRes) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
            collRes = ctx.TryCollect(std::get<EncodingTicket>(dispRes));
        }
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collRes));
        if (!std::holds_alternative<std::unique_ptr<RecordedFrame>>(collRes)) {
            (void)ctx.Discard(slot);
            return {};
        }
        auto       rec    = std::move(std::get<std::unique_ptr<RecordedFrame>>(collRes));
        const auto subRes = ctx.Submit(rec, {}, readbacks);
        EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(subRes))
            << (std::holds_alternative<SubmissionRejected>(subRes) ? std::get<SubmissionRejected>(subRes).error.message : "rejected");
        if (!std::holds_alternative<SubmissionAccepted>(subRes)) {
            rec.reset();
            (void)ctx.Discard(slot);
            return {};
        }

        std::array<FrameCompletion, 1> completed{};
        const auto                     waitDeadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < waitDeadline) {
            if (ctx.PollCompleted(completed) == 1u) {
                return std::move(completed[0]);
            }
            std::this_thread::yield();
        }
        ADD_FAILURE() << "Timed out waiting for frame completion";
        return {};
    }

    // Builds a valid MSAA X4 D32 depth resolve graph; verified by AnalyzeFrameGraph before backend Compile.
    std::shared_ptr<const FrozenFrameGraph> BuildMsaaDepthResolveGraph(uint64_t         graphId,
                                                                       IRenderBackend  &backend,
                                                                       ShaderHandle     solidShader,
                                                                       ImageHandle      resolvedDepthImg,
                                                                       DepthResolveMode mode)
    {
        const auto resolvedDesc = backend.GetImageDesc(resolvedDepthImg);
        EXPECT_TRUE(resolvedDesc.has_value());
        const auto reflection = backend.GetShaderReflection(solidShader);
        EXPECT_NE(reflection, nullptr);

        FrameGraphData data{};
        data.shaders.push_back(GraphShaderMetadata{solidShader, reflection});

        // Index 0: transient X4 MSAA depth.
        FrameGraphImage msaaDepth{};
        msaaDepth.transient              = true;
        msaaDepth.initial                = ImageLayout::UNDEFINED;
        msaaDepth.final                  = ImageLayout::GENERAL;
        msaaDepth.descriptor.imageType   = ImageType::IMAGE_2D;
        msaaDepth.descriptor.format      = PixelFormat::D32;
        msaaDepth.descriptor.extent      = resolvedDesc->extent;
        msaaDepth.descriptor.mipLevels   = 1u;
        msaaDepth.descriptor.arrayLayers = 1u;
        msaaDepth.descriptor.samples     = SampleCount::X4;
        msaaDepth.descriptor.usage       = ImageUsageFlagBit::DEPTH_STENCIL;
        data.images.push_back(msaaDepth);

        // Index 1: imported X1 resolved depth.
        FrameGraphImage resolvedDepth{};
        resolvedDepth.image       = resolvedDepthImg;
        resolvedDepth.descriptor  = ToImageDescriptor(*resolvedDesc);
        resolvedDepth.initial     = ImageLayout::UNDEFINED;
        resolvedDepth.final       = ImageLayout::TRANSFER_SRC;
        resolvedDepth.initialized = false;
        data.images.push_back(resolvedDepth);

        // Index 2: transient X4 MSAA color (keeps solid quad shader's SV_Target valid).
        FrameGraphImage msaaColor{};
        msaaColor.transient              = true;
        msaaColor.initial                = ImageLayout::UNDEFINED;
        msaaColor.final                  = ImageLayout::GENERAL;
        msaaColor.descriptor.imageType   = ImageType::IMAGE_2D;
        msaaColor.descriptor.format      = PixelFormat::RGBA8_UNORM;
        msaaColor.descriptor.extent      = resolvedDesc->extent;
        msaaColor.descriptor.mipLevels   = 1u;
        msaaColor.descriptor.arrayLayers = 1u;
        msaaColor.descriptor.samples     = SampleCount::X4;
        msaaColor.descriptor.usage       = ImageUsageFlagBit::RENDER_TARGET;
        data.images.push_back(msaaColor);

        FrameRasterPass pass{};
        pass.color         = GraphImageHandle{graphId, 2u};
        pass.load          = LoadOp::CLEAR;
        pass.store         = StoreOp::DONT_CARE;
        pass.clear         = ClearValue{0.f, 0.f, 0.f, 1.f};
        pass.depth         = RasterDepthAttachment{GraphImageHandle{graphId, 0u},
                                                   LoadOp::CLEAR,
                                                   StoreOp::DONT_CARE,
                                                   1.f,
                                                   {},
                                                   RasterDepthResolve{GraphImageHandle{graphId, 1u}, {}, mode},
                                                   false};
        pass.sideEffect    = true;

        RasterDraw draw{};
        draw.shader                = solidShader;
        draw.command.vertexCount   = 3u;
        draw.command.instanceCount = 1u;
        draw.depth.test            = true;
        draw.depth.write           = true;
        draw.depth.compare         = CompareOp::ALWAYS;
        pass.draws.push_back(std::move(draw));

        data.passes.emplace_back(std::move(pass));
        data.imageExports.push_back(GraphImageHandle{graphId, 1u});
        return std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
    }

    // Shared helper running 100 static frames + texture swap miss + >2048 unique sampler LRU stress.
    void RunSteadyStateCacheAndSamplerLruSuite(IRenderBackend &backend,
                                               IFrameContext  &ctx,
                                               ShaderHandle    matShader,
                                               ShaderHandle    lruShader,
                                               bool            verifyGpuPixels)
    {
        const auto matRefl = backend.GetShaderReflection(matShader);
        const auto lruRefl = backend.GetShaderReflection(lruShader);
        ASSERT_NE(matRefl, nullptr);
        ASSERT_NE(lruRefl, nullptr);

        // Persistent UBO, textures A (red) & B (green), sampler, and output color target.
        BackendBufferDesc uboDesc{};
        uboDesc.size  = 256u;
        uboDesc.usage = BufferUsageFlagBit::UNIFORM | BufferUsageFlagBit::TRANSFER_DST;
        const auto ubo = std::get<BufferHandle>(backend.CreateBuffer(uboDesc));
        ASSERT_TRUE(ubo.IsValid());

        std::array<uint8_t, 256> uboBytes{};
        const std::array<float, 4> tint{1.f, 1.f, 1.f, 1.f};
        std::memcpy(uboBytes.data(), tint.data(), sizeof(tint));
        ASSERT_TRUE(UploadBufferBytes(backend, ubo, uboBytes));

        BackendImageDesc texDesc{};
        texDesc.imageType = ImageType::IMAGE_2D;
        texDesc.format    = PixelFormat::RGBA8_UNORM;
        texDesc.extent    = Extent3D{4u, 4u, 1u};
        texDesc.usage     = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
        const auto texA   = std::get<ImageHandle>(backend.CreateImage(texDesc));
        const auto texB   = std::get<ImageHandle>(backend.CreateImage(texDesc));
        ASSERT_TRUE(texA.IsValid() && texB.IsValid());

        std::vector<uint8_t> redPixels(4u * 4u * 4u);
        std::vector<uint8_t> greenPixels(4u * 4u * 4u);
        for (size_t i = 0; i < 16u; ++i) {
            redPixels[i * 4u + 0u]   = 255u;
            redPixels[i * 4u + 3u]   = 255u;
            greenPixels[i * 4u + 1u] = 255u;
            greenPixels[i * 4u + 3u] = 255u;
        }
        ASSERT_TRUE(UploadImageBytes(backend, texA, texDesc.extent, redPixels));
        ASSERT_TRUE(UploadImageBytes(backend, texB, texDesc.extent, greenPixels));

        BackendImageDesc outDesc{};
        outDesc.imageType = ImageType::IMAGE_2D;
        outDesc.format    = PixelFormat::RGBA8_UNORM;
        outDesc.extent    = Extent3D{8u, 8u, 1u};
        outDesc.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
        const auto outImg = std::get<ImageHandle>(backend.CreateImage(outDesc));
        ASSERT_TRUE(outImg.IsValid());

        const auto baseSampler = std::get<SamplerHandle>(backend.CreateSampler(BackendSamplerDesc{}));
        ASSERT_TRUE(baseSampler.IsValid());

        auto buildMaterialGraph = [&](uint64_t graphId, ImageHandle sampledTex) {
            FrameGraphData data{};
            data.shaders.push_back(GraphShaderMetadata{matShader, matRefl});
            data.samplers.push_back(GraphSamplerMetadata{baseSampler, BackendSamplerDesc{}});

            FrameGraphBuffer uboDecl{};
            uboDecl.buffer      = ubo;
            uboDecl.usage       = uboDesc.usage;
            uboDecl.size        = uboDesc.size;
            uboDecl.initial     = CopyBufferState::COMMON;
            uboDecl.final       = CopyBufferState::COMMON;
            uboDecl.initialized = true;
            data.buffers.push_back(uboDecl);

            FrameGraphImage texDecl{};
            texDecl.image       = sampledTex;
            texDecl.descriptor  = ToImageDescriptor(texDesc);
            texDecl.initial     = ImageLayout::SHADER_READ_ONLY;
            texDecl.final       = ImageLayout::SHADER_READ_ONLY;
            texDecl.initialized = true;
            data.images.push_back(texDecl);

            FrameGraphImage outDecl{};
            outDecl.image       = outImg;
            outDecl.descriptor  = ToImageDescriptor(outDesc);
            outDecl.initial     = ImageLayout::UNDEFINED;
            outDecl.final       = ImageLayout::TRANSFER_SRC;
            outDecl.initialized = false;
            data.images.push_back(outDecl);

            FrameRasterPass pass{};
            pass.color      = GraphImageHandle{graphId, 1u};
            pass.load       = LoadOp::CLEAR;
            pass.store      = StoreOp::STORE;
            pass.clear      = ClearValue{0.f, 0.f, 0.f, 1.f};
            pass.sideEffect = true;

            RasterDraw draw{};
            draw.shader                = matShader;
            draw.command.vertexCount   = 3u;
            draw.command.instanceCount = 1u;

            RasterBindingDraft draft{};
            draft.uniforms.push_back(RasterUniformBinding{0u, 0u, RasterBufferRange{GraphBufferHandle{graphId, 0u}, 0u, 256u}, 0u});
            draft.images.push_back(RasterImageBinding{0u, 1u, GraphImageHandle{graphId, 0u}, RasterImageView{}, false});
            draft.samplers.push_back(RasterSamplerBinding{0u, 2u, baseSampler});
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, *matRefl, std::move(draft))));

            pass.draws.push_back(std::move(draw));
            data.passes.emplace_back(std::move(pass));
            data.imageExports.push_back(GraphImageHandle{graphId, 1u});
            return std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
        };

        // Run 4 warmup + 100 steady-state frames referencing persistent (ubo, texA, baseSampler).
        uint64_t highWaterAtFrame20  = 0u;
        uint64_t highWaterAtFrame100 = 0u;
        for (uint32_t f = 0; f < 104u; ++f) {
            const auto graph = buildMaterialGraph(2000u + f, texA);
            std::vector<ReadbackRequest> rbs;
            if (verifyGpuPixels && f == 103u) {
                ReadbackRequest rb{};
                rb.requestId = 103u;
                rb.kind      = ReadbackKind::IMAGE;
                rb.image     = outImg;
                rb.subRange  = ImageSubRange{0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
                rb.extent    = outDesc.extent;
                rbs.push_back(rb);
            }
            const auto comp = RunFrameAndWait(ctx, graph, rbs);
            ASSERT_EQ(comp.status, FrameCompletionStatus::COMPLETE) << "Failed at frame " << f;

            if (f >= 2u) {
                EXPECT_GT(comp.telemetry.bindingGroupCacheHits, 0u) << "Expected BindingGroupCache hit at frame " << f;
            }
            if (f >= 4u) {
                EXPECT_EQ(comp.telemetry.nativeObjectsCreated, 0u) << "Unexpected native object creation in steady state at frame " << f;
                EXPECT_EQ(comp.telemetry.bindingGroupCacheMisses, 0u) << "Unexpected BindingGroupCache miss in steady state at frame " << f;
            }
            if (f == 20u) {
                highWaterAtFrame20 = comp.telemetry.ringHighWaterBytes;
            }
            if (f == 100u) {
                highWaterAtFrame100 = comp.telemetry.ringHighWaterBytes;
            }
            if (verifyGpuPixels && f == 103u) {
                const auto readbacks = ctx.ConsumeReadbacks();
                ASSERT_EQ(readbacks.size(), 1u);
                ASSERT_TRUE(readbacks[0].succeeded);
                ASSERT_GE(readbacks[0].payload.size(), 4u);
                EXPECT_GE(readbacks[0].payload[0], 240u);
                EXPECT_LE(readbacks[0].payload[1], 15u);
            }
        }
        EXPECT_LE(highWaterAtFrame100, highWaterAtFrame20) << "ringHighWaterBytes grew during steady state";

        // Swap texA -> texB: must trigger an automatic BindingGroupCache miss and render green.
        {
            const auto                   graph = buildMaterialGraph(2200u, texB);
            std::vector<ReadbackRequest> rbs;
            if (verifyGpuPixels) {
                ReadbackRequest rb{};
                rb.requestId = 200u;
                rb.kind      = ReadbackKind::IMAGE;
                rb.image     = outImg;
                rb.subRange  = ImageSubRange{0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
                rb.extent    = outDesc.extent;
                rbs.push_back(rb);
            }
            const auto comp = RunFrameAndWait(ctx, graph, rbs);
            ASSERT_EQ(comp.status, FrameCompletionStatus::COMPLETE);
            EXPECT_GT(comp.telemetry.bindingGroupCacheMisses, 0u) << "Texture change must trigger BindingGroupCache miss";
            if (verifyGpuPixels) {
                const auto readbacks = ctx.ConsumeReadbacks();
                ASSERT_EQ(readbacks.size(), 1u);
                ASSERT_TRUE(readbacks[0].succeeded);
                ASSERT_GE(readbacks[0].payload.size(), 4u);
                EXPECT_LE(readbacks[0].payload[0], 15u);
                EXPECT_GE(readbacks[0].payload[1], 240u);
            }
        }

        // Subsequent frame with texB hits cache again.
        {
            const auto comp = RunFrameAndWait(ctx, buildMaterialGraph(2201u, texB));
            ASSERT_EQ(comp.status, FrameCompletionStatus::COMPLETE);
            EXPECT_GT(comp.telemetry.bindingGroupCacheHits, 0u);
            EXPECT_EQ(comp.telemetry.bindingGroupCacheMisses, 0u);
        }

        // Bounded Sampler table LRU stress: > 2048 unique 4-sampler permutations (60 frames x 40 draws = 2400).
        constexpr uint32_t          kSamplerPool = 16u;
        std::vector<SamplerHandle>  samplers;
        std::vector<BackendSamplerDesc> samplerDescs;
        samplers.reserve(kSamplerPool);
        samplerDescs.reserve(kSamplerPool);
        for (uint32_t s = 0; s < kSamplerPool; ++s) {
            BackendSamplerDesc sd{};
            sd.minFilter    = (s & 1u) ? Filter::NEAREST : Filter::LINEAR;
            sd.magFilter    = (s & 2u) ? Filter::NEAREST : Filter::LINEAR;
            sd.addressModeU = (s & 4u) ? WrapMode::CLAMP_TO_EDGE : WrapMode::REPEAT;
            sd.minLod       = static_cast<float>(s) * 0.25f;
            sd.maxLod       = 10.f + static_cast<float>(s);
            const auto h    = std::get<SamplerHandle>(backend.CreateSampler(sd));
            ASSERT_TRUE(h.IsValid());
            samplers.push_back(h);
            samplerDescs.push_back(sd);
        }

        uint32_t permIndex = 0u;
        for (uint32_t f = 0; f < 60u; ++f) {
            const uint64_t graphId = 3000u + f;
            FrameGraphData data{};
            data.shaders.push_back(GraphShaderMetadata{lruShader, lruRefl});
            for (uint32_t s = 0; s < kSamplerPool; ++s) {
                data.samplers.push_back(GraphSamplerMetadata{samplers[s], samplerDescs[s]});
            }

            FrameGraphBuffer uboDecl{};
            uboDecl.buffer      = ubo;
            uboDecl.usage       = uboDesc.usage;
            uboDecl.size        = uboDesc.size;
            uboDecl.initial     = CopyBufferState::COMMON;
            uboDecl.final       = CopyBufferState::COMMON;
            uboDecl.initialized = true;
            data.buffers.push_back(uboDecl);

            FrameGraphImage texDecl{};
            texDecl.image       = texA;
            texDecl.descriptor  = ToImageDescriptor(texDesc);
            texDecl.initial     = ImageLayout::SHADER_READ_ONLY;
            texDecl.final       = ImageLayout::SHADER_READ_ONLY;
            texDecl.initialized = true;
            data.images.push_back(texDecl);

            FrameGraphImage outDecl{};
            outDecl.image       = outImg;
            outDecl.descriptor  = ToImageDescriptor(outDesc);
            outDecl.initial     = ImageLayout::UNDEFINED;
            outDecl.final       = ImageLayout::TRANSFER_SRC;
            outDecl.initialized = false;
            data.images.push_back(outDecl);

            FrameRasterPass pass{};
            pass.color      = GraphImageHandle{graphId, 1u};
            pass.load       = LoadOp::CLEAR;
            pass.store      = StoreOp::STORE;
            pass.clear      = ClearValue{0.f, 0.f, 0.f, 1.f};
            pass.sideEffect = true;

            for (uint32_t d = 0; d < 40u; ++d) {
                const uint32_t s0 = (permIndex) & 15u;
                const uint32_t s1 = (permIndex >> 4u) & 15u;
                const uint32_t s2 = (permIndex >> 8u) & 15u;
                const uint32_t s3 = (permIndex >> 12u) & 15u;
                ++permIndex;

                RasterDraw draw{};
                draw.shader                = lruShader;
                draw.command.vertexCount   = 3u;
                draw.command.instanceCount = 1u;

                RasterBindingDraft draft{};
                draft.uniforms.push_back(RasterUniformBinding{0u, 0u, RasterBufferRange{GraphBufferHandle{graphId, 0u}, 0u, 256u}, 0u});
                draft.images.push_back(RasterImageBinding{0u, 1u, GraphImageHandle{graphId, 0u}, RasterImageView{}, false});
                draft.samplers.push_back(RasterSamplerBinding{0u, 2u, samplers[s0]});
                draft.samplers.push_back(RasterSamplerBinding{0u, 3u, samplers[s1]});
                draft.samplers.push_back(RasterSamplerBinding{0u, 4u, samplers[s2]});
                draft.samplers.push_back(RasterSamplerBinding{0u, 5u, samplers[s3]});
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, *lruRefl, std::move(draft))));
                pass.draws.push_back(std::move(draw));
            }
            data.passes.emplace_back(std::move(pass));
            data.imageExports.push_back(GraphImageHandle{graphId, 1u});

            const auto graph = std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
            const auto comp  = RunFrameAndWait(ctx, graph);
            ASSERT_EQ(comp.status, FrameCompletionStatus::COMPLETE) << "Sampler LRU OOM/failure at frame " << f << " (perm=" << permIndex << ")";
        }
        EXPECT_GT(permIndex, 2048u);

        ctx.WaitIdle();
        for (const auto s : samplers) {
            (void)backend.DestroySampler(s);
        }
        (void)backend.DestroySampler(baseSampler);
        (void)backend.DestroyImage(outImg);
        (void)backend.DestroyImage(texA);
        (void)backend.DestroyImage(texB);
        (void)backend.DestroyBuffer(ubo);
    }

    // Tests 12-byte format readback (when supported), non-aligned width=5 readback, context-tracked unreferenced readback,
    // TRANSFER_SRC missing rejection, and overflow rejection.
    void RunReadbackEdgeCases(IRenderBackend &backend, IFrameContext &ctx)
    {
        // Dummy buffer graph used for readbacks targeting images NOT referenced by the graph.
        BackendBufferDesc dummyDesc{};
        dummyDesc.size     = 64u;
        dummyDesc.usage    = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST;
        const auto srcRes  = backend.CreateBuffer(dummyDesc);
        ASSERT_TRUE(std::holds_alternative<BufferHandle>(srcRes))
            << (std::holds_alternative<FrameError>(srcRes) ? std::get<FrameError>(srcRes).message : "unknown");
        const auto dstRes = backend.CreateBuffer(dummyDesc);
        ASSERT_TRUE(std::holds_alternative<BufferHandle>(dstRes))
            << (std::holds_alternative<FrameError>(dstRes) ? std::get<FrameError>(dstRes).message : "unknown");
        const auto dummySrc = std::get<BufferHandle>(srcRes);
        const auto dummyDst = std::get<BufferHandle>(dstRes);
        ASSERT_TRUE(dummySrc.IsValid() && dummyDst.IsValid());

        auto makeDummyGraph = [&](uint64_t graphId) {
            FrameGraphData data{};
            FrameGraphBuffer s{};
            s.buffer      = dummySrc;
            s.usage       = dummyDesc.usage;
            s.size        = 64u;
            s.initial     = CopyBufferState::COMMON;
            s.final       = CopyBufferState::COMMON;
            s.initialized = true;
            data.buffers.push_back(s);

            FrameGraphBuffer d{};
            d.buffer      = dummyDst;
            d.usage       = dummyDesc.usage;
            d.size        = 64u;
            d.initial     = CopyBufferState::COMMON;
            d.final       = CopyBufferState::COMMON;
            d.initialized = false;
            data.buffers.push_back(d);

            BufferCopyPass cp{};
            cp.source      = GraphBufferHandle{graphId, 0u};
            cp.destination = GraphBufferHandle{graphId, 1u};
            cp.size        = 64u;
            cp.sideEffect  = true;
            data.passes.emplace_back(cp);
            data.exports.push_back(GraphBufferExport{cp.destination, 0u, 64u});
            return std::make_shared<const FrozenFrameGraph>(graphId, std::move(data));
        };

        // 1. Non-aligned 5x3 RGBA8_UNORM image (row=20B, unaligned to 256B), unreferenced in graph -> uses context-tracked state.
        {
            BackendImageDesc imgDesc{};
            imgDesc.imageType = ImageType::IMAGE_2D;
            imgDesc.format    = PixelFormat::RGBA8_UNORM;
            imgDesc.extent    = Extent3D{5u, 3u, 1u};
            imgDesc.usage     = ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::SAMPLED;
            const auto imgRes = backend.CreateImage(imgDesc);
            ASSERT_TRUE(std::holds_alternative<ImageHandle>(imgRes))
                << (std::holds_alternative<FrameError>(imgRes) ? std::get<FrameError>(imgRes).message : "unknown");
            const auto img = std::get<ImageHandle>(imgRes);
            ASSERT_TRUE(img.IsValid());

            std::vector<uint8_t> expected(5u * 3u * 4u);
            for (size_t i = 0; i < expected.size(); ++i) {
                expected[i] = static_cast<uint8_t>((i * 13u + 7u) & 0xFFu);
            }
            ASSERT_TRUE(UploadImageBytes(backend, img, imgDesc.extent, expected));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx.TrackImage(img, ImageBoundaryState{ImageLayout::SHADER_READ_ONLY})));

            ReadbackRequest rb{};
            rb.requestId = 501u;
            rb.kind      = ReadbackKind::IMAGE;
            rb.image     = img;
            rb.subRange  = ImageSubRange{0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
            rb.extent    = imgDesc.extent;
            const std::array<ReadbackRequest, 1> rbs{rb};
            const auto                           comp = RunFrameAndWait(ctx, makeDummyGraph(6000u), rbs);
            ASSERT_EQ(comp.status, FrameCompletionStatus::COMPLETE);

            const auto readbacks = ctx.ConsumeReadbacks();
            ASSERT_EQ(readbacks.size(), 1u);
            ASSERT_TRUE(readbacks[0].succeeded) << readbacks[0].error.message;
            EXPECT_EQ(readbacks[0].payload, expected);

            (void)ctx.UntrackImage(img);
            (void)backend.DestroyImage(img);
        }

        // 2. 12-byte texel format (RGB32_SFLOAT / RGB32_UINT, 5x3 = 60B/row -> tests lcm(256, 12)=768 alignment) when supported.
        {
            const std::array<PixelFormat, 2> twelveByteFormats{PixelFormat::RGB32_SFLOAT, PixelFormat::RGB32_UINT};
            for (size_t fmtIdx = 0; fmtIdx < twelveByteFormats.size(); ++fmtIdx) {
                BackendImageDesc rgbDesc{};
                rgbDesc.imageType = ImageType::IMAGE_2D;
                rgbDesc.format    = twelveByteFormats[fmtIdx];
                rgbDesc.extent    = Extent3D{5u, 3u, 1u};
                rgbDesc.usage     = ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::SAMPLED;
                const auto rgbRes = backend.CreateImage(rgbDesc);
                if (std::holds_alternative<FrameError>(rgbRes)) {
                    const auto &err = std::get<FrameError>(rgbRes);
                    EXPECT_TRUE(err.code == FrameErrorCode::UNSUPPORTED || err.code == FrameErrorCode::INVALID_ARGUMENT) << err.message;
                    continue;
                }
                const auto         rgbImg = std::get<ImageHandle>(rgbRes);
                std::vector<uint8_t> expected(5u * 3u * 12u);
                if (rgbDesc.format == PixelFormat::RGB32_SFLOAT) {
                    std::vector<float> floats(5u * 3u * 3u);
                    for (size_t i = 0; i < floats.size(); ++i) {
                        floats[i] = static_cast<float>(i) + 0.25f;
                    }
                    std::memcpy(expected.data(), floats.data(), expected.size());
                } else {
                    std::vector<uint32_t> uints(5u * 3u * 3u);
                    for (size_t i = 0; i < uints.size(); ++i) {
                        uints[i] = static_cast<uint32_t>(i * 17u + 3u);
                    }
                    std::memcpy(expected.data(), uints.data(), expected.size());
                }
                if (UploadImageBytes(backend, rgbImg, rgbDesc.extent, expected)) {
                    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
                        ctx.TrackImage(rgbImg, ImageBoundaryState{ImageLayout::SHADER_READ_ONLY})));
                    ReadbackRequest rb{};
                    rb.requestId = 502u;
                    rb.kind      = ReadbackKind::IMAGE;
                    rb.image     = rgbImg;
                    rb.subRange  = ImageSubRange{0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
                    rb.extent    = rgbDesc.extent;
                    const std::array<ReadbackRequest, 1> rbs{rb};
                    const auto                           comp = RunFrameAndWait(ctx, makeDummyGraph(6001u), rbs);
                    ASSERT_EQ(comp.status, FrameCompletionStatus::COMPLETE);

                    const auto readbacks = ctx.ConsumeReadbacks();
                    ASSERT_EQ(readbacks.size(), 1u);
                    ASSERT_TRUE(readbacks[0].succeeded) << readbacks[0].error.message;
                    EXPECT_EQ(readbacks[0].payload, expected);
                    (void)ctx.UntrackImage(rgbImg);
                }
                (void)backend.DestroyImage(rgbImg);
                break;
            }
        }

        // 3. Readback on image missing TRANSFER_SRC MUST be rejected cleanly without validation errors.
        {
            BackendImageDesc noSrcImgDesc{};
            noSrcImgDesc.imageType = ImageType::IMAGE_2D;
            noSrcImgDesc.format    = PixelFormat::RGBA8_UNORM;
            noSrcImgDesc.extent    = Extent3D{4u, 4u, 1u};
            noSrcImgDesc.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
            const auto noSrcRes    = backend.CreateImage(noSrcImgDesc);
            ASSERT_TRUE(std::holds_alternative<ImageHandle>(noSrcRes))
                << (std::holds_alternative<FrameError>(noSrcRes) ? std::get<FrameError>(noSrcRes).message : "unknown");
            const auto noSrcImg = std::get<ImageHandle>(noSrcRes);
            ASSERT_TRUE(noSrcImg.IsValid());

            const auto slotRes = ctx.BeginSlot();
            ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes))
                << (std::holds_alternative<FrameError>(slotRes) ? std::get<FrameError>(slotRes).message : "FrameBusy");
            const auto slot = std::get<BackendFrameSlot>(slotRes);

            auto compRes = ctx.Compile(slot, makeDummyGraph(6002u));
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compRes))
                << (std::holds_alternative<FrameError>(compRes) ? std::get<FrameError>(compRes).message : "FrameNoWork");
            auto       comp    = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compRes));
            const auto dispRes = ctx.Dispatch(comp, nullptr);
            ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispRes))
                << (std::holds_alternative<FrameError>(dispRes) ? std::get<FrameError>(dispRes).message : "unknown");
            const auto tk       = std::get<EncodingTicket>(dispRes);
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            auto       coll     = ctx.TryCollect(tk);
            while (std::holds_alternative<FramePending>(coll) && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::yield();
                coll = ctx.TryCollect(tk);
            }
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(coll))
                << (std::holds_alternative<FrameError>(coll) ? std::get<FrameError>(coll).message : "collect failed");
            auto rec = std::move(std::get<std::unique_ptr<RecordedFrame>>(coll));

            ReadbackRequest badImgRb{};
            badImgRb.requestId = 503u;
            badImgRb.kind      = ReadbackKind::IMAGE;
            badImgRb.image     = noSrcImg;
            badImgRb.subRange  = ImageSubRange{0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
            badImgRb.extent    = noSrcImgDesc.extent;
            const std::array<ReadbackRequest, 1> badImgRbs{badImgRb};
            const auto                           subImg = ctx.Submit(rec, {}, badImgRbs);
            if (std::holds_alternative<SubmissionRejected>(subImg)) {
                // Rejected Submit does not consume rec; release borrower before discarding slot.
                rec.reset();
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx.Discard(slot)));
            } else {
                ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(subImg));
                ctx.WaitIdle();
                std::array<FrameCompletion, 1> done{};
                (void)ctx.PollCompleted(done);
                const auto rbs = ctx.ConsumeReadbacks();
                ASSERT_EQ(rbs.size(), 1u);
                EXPECT_FALSE(rbs[0].succeeded);
            }
            (void)backend.DestroyImage(noSrcImg);
        }

        // 4. Readback multiplication / offset overflow must fail closed.
        {
            const auto slotRes = ctx.BeginSlot();
            ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes))
                << (std::holds_alternative<FrameError>(slotRes) ? std::get<FrameError>(slotRes).message : "FrameBusy");
            const auto slot = std::get<BackendFrameSlot>(slotRes);

            auto compRes = ctx.Compile(slot, makeDummyGraph(6003u));
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compRes))
                << (std::holds_alternative<FrameError>(compRes) ? std::get<FrameError>(compRes).message : "FrameNoWork");
            auto       comp    = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compRes));
            const auto dispRes = ctx.Dispatch(comp, nullptr);
            ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispRes))
                << (std::holds_alternative<FrameError>(dispRes) ? std::get<FrameError>(dispRes).message : "unknown");
            const auto tk       = std::get<EncodingTicket>(dispRes);
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            auto       coll     = ctx.TryCollect(tk);
            while (std::holds_alternative<FramePending>(coll) && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::yield();
                coll = ctx.TryCollect(tk);
            }
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(coll))
                << (std::holds_alternative<FrameError>(coll) ? std::get<FrameError>(coll).message : "collect failed");
            auto rec = std::move(std::get<std::unique_ptr<RecordedFrame>>(coll));

            ReadbackRequest overflowRb{};
            overflowRb.requestId = 504u;
            overflowRb.kind      = ReadbackKind::BUFFER;
            overflowRb.buffer    = dummyDst;
            overflowRb.offset    = std::numeric_limits<uint64_t>::max() - 8u;
            overflowRb.size      = 32u;
            const std::array<ReadbackRequest, 1> overflowRbs{overflowRb};
            const auto                           subOv = ctx.Submit(rec, {}, overflowRbs);
            if (std::holds_alternative<SubmissionRejected>(subOv)) {
                // Rejected Submit does not consume rec; release borrower before discarding slot.
                rec.reset();
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx.Discard(slot)));
            } else {
                ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(subOv));
                ctx.WaitIdle();
                std::array<FrameCompletion, 1> done{};
                (void)ctx.PollCompleted(done);
                const auto rbs = ctx.ConsumeReadbacks();
                ASSERT_EQ(rbs.size(), 1u);
                EXPECT_FALSE(rbs[0].succeeded);
            }
        }

        ctx.WaitIdle();
        (void)backend.DestroyBuffer(dummySrc);
        (void)backend.DestroyBuffer(dummyDst);
    }

} // namespace

TEST(DescriptorsAndCapabilityTierBlindTest, Vulkan12ConfigDefaultsValidation)
{
    const VulkanConfig vkCfg{};
    EXPECT_TRUE(vkCfg.dynamicRendering);
    EXPECT_TRUE(vkCfg.allowSynchronization2);
    EXPECT_TRUE(vkCfg.allowDescriptorIndexing);
    EXPECT_TRUE(vkCfg.allowDepthStencilResolve);
    EXPECT_TRUE(vkCfg.allowDedicatedTransferQueue);

    const RenderBackendInit init{};
    EXPECT_FALSE(init.forceDisableBindless);
    EXPECT_FALSE(init.forceDisableDepthStencilResolve);
    EXPECT_FALSE(init.forceDisableResidencySet);
}

TEST(DescriptorsAndCapabilityTierBlindTest, MockDepthStencilResolveUnsupportedCapabilityContract)
{
    // Disabled supportsDepthStencilResolve MUST fail Compile with FrameErrorCode::UNSUPPORTED.
    {
        MockRenderBackendConfig cfg{};
        cfg.capabilities.supportsDepthStencilResolve   = false;
        cfg.capabilities.supportedDepthResolveModeMask = 0u;
        MockRenderBackend backend(cfg);
        EXPECT_FALSE(backend.GetCapabilities().supportsDepthStencilResolve);

        auto ctx = CreateTestContext(backend, 2u);
        ASSERT_NE(ctx, nullptr);

        const ShaderHandle solidShader = CreateNativeRasterShader(backend, kSolidQuadSource);
        ASSERT_TRUE(solidShader.IsValid());

        BackendImageDesc depthDesc{};
        depthDesc.imageType = ImageType::IMAGE_2D;
        depthDesc.format    = PixelFormat::D32;
        depthDesc.extent    = Extent3D{16u, 16u, 1u};
        depthDesc.samples   = SampleCount::X1;
        depthDesc.usage     = ImageUsageFlagBit::DEPTH_STENCIL | ImageUsageFlagBit::TRANSFER_SRC;
        const auto resolved = std::get<ImageHandle>(backend.CreateImage(depthDesc));
        ASSERT_TRUE(resolved.IsValid());

        for (const DepthResolveMode mode : {DepthResolveMode::MINIMUM, DepthResolveMode::MAXIMUM}) {
            const auto graph = BuildMsaaDepthResolveGraph(100u + static_cast<uint64_t>(mode), backend, solidShader, resolved, mode);
            ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(AnalyzeFrameGraph(*graph)));

            const auto slot = std::get<BackendFrameSlot>(ctx->BeginSlot());
            const auto comp = ctx->Compile(slot, graph);
            ASSERT_TRUE(std::holds_alternative<FrameError>(comp));
            EXPECT_EQ(std::get<FrameError>(comp).code, FrameErrorCode::UNSUPPORTED);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot)));
        }

        (void)backend.DestroyImage(resolved);
        (void)backend.DestroyShader(solidShader);
    }

    // Enabled supportsDepthStencilResolve with MINIMUM | MAXIMUM mask compiles cleanly.
    {
        MockRenderBackendConfig cfg{};
        cfg.capabilities.supportsDepthStencilResolve = true;
        cfg.capabilities.supportedDepthResolveModeMask =
            static_cast<uint8_t>(DepthResolveModeFlagBit::MINIMUM) | static_cast<uint8_t>(DepthResolveModeFlagBit::MAXIMUM);
        MockRenderBackend backend(cfg);
        EXPECT_TRUE(backend.GetCapabilities().supportsDepthStencilResolve);

        auto ctx = CreateTestContext(backend, 2u);
        ASSERT_NE(ctx, nullptr);

        const ShaderHandle solidShader = CreateNativeRasterShader(backend, kSolidQuadSource);
        BackendImageDesc   depthDesc{};
        depthDesc.imageType = ImageType::IMAGE_2D;
        depthDesc.format    = PixelFormat::D32;
        depthDesc.extent    = Extent3D{16u, 16u, 1u};
        depthDesc.samples   = SampleCount::X1;
        depthDesc.usage     = ImageUsageFlagBit::DEPTH_STENCIL | ImageUsageFlagBit::TRANSFER_SRC;
        const auto resolved = std::get<ImageHandle>(backend.CreateImage(depthDesc));

        const auto graph   = BuildMsaaDepthResolveGraph(110u, backend, solidShader, resolved, DepthResolveMode::MINIMUM);
        const auto slotRes = ctx->BeginSlot();
        ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
        const auto slot = std::get<BackendFrameSlot>(slotRes);
        {
            const auto comp = ctx->Compile(slot, graph);
            EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(comp));
        }
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(slot)));

        (void)backend.DestroyImage(resolved);
        (void)backend.DestroyShader(solidShader);
    }
}

TEST(DescriptorsAndCapabilityTierBlindTest, MockSteadyState100FramesBindingGroupCacheAndSamplerLru)
{
    MockRenderBackendConfig cfg{};
    cfg.autoCompleteOnSubmit = true;
    MockRenderBackend backend(cfg);

    auto ctx = CreateTestContext(backend, 2u);
    ASSERT_NE(ctx, nullptr);

    const ShaderHandle matShader = CreateNativeRasterShader(backend, kMaterialTexSource);
    const ShaderHandle lruShader = CreateNativeRasterShader(backend, kFourSamplerLruSource);
    ASSERT_TRUE(matShader.IsValid() && lruShader.IsValid());

    RunSteadyStateCacheAndSamplerLruSuite(backend, *ctx, matShader, lruShader, false);

    (void)backend.DestroyShader(matShader);
    (void)backend.DestroyShader(lruShader);
}

TEST(DescriptorsAndCapabilityTierBlindTest, NativeVulkanDepthResolveForcedDisableReturnsUnsupported)
{
    // Case A: RenderBackendInit::forceDisableDepthStencilResolve = true.
    {
        Instance::Descriptor desc{};
        desc.appName          = "BlindVkDepthResolveForceDisable";
        desc.engineName       = "SkyEngine";
        desc.enableDebugLayer = true;
        desc.api              = API::VULKAN;
        auto acquired         = Instance::Get()->Acquire(desc);
        if (std::holds_alternative<GpuError>(acquired)) {
            GTEST_SKIP() << "Vulkan adapter unavailable";
        }
        auto session = std::move(std::get<std::unique_ptr<Instance::DeviceSession>>(acquired));

        RenderBackendInit init{};
        init.forceDisableDepthStencilResolve = true;
        auto bkRes                           = session->GetDevice()->CreateRenderBackend(init);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(bkRes));
        auto backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(bkRes));
        EXPECT_FALSE(backend->GetCapabilities().supportsDepthStencilResolve);

        auto               ctx         = CreateTestContext(*backend, 2u);
        const ShaderHandle solidShader = CreateNativeRasterShader(*backend, kSolidQuadSource);
        ASSERT_TRUE(solidShader.IsValid());

        BackendImageDesc depthDesc{};
        depthDesc.imageType = ImageType::IMAGE_2D;
        depthDesc.format    = PixelFormat::D32;
        depthDesc.extent    = Extent3D{16u, 16u, 1u};
        depthDesc.usage     = ImageUsageFlagBit::DEPTH_STENCIL | ImageUsageFlagBit::TRANSFER_SRC;
        const auto resolved = std::get<ImageHandle>(backend->CreateImage(depthDesc));
        ASSERT_TRUE(resolved.IsValid());

        for (const DepthResolveMode mode : {DepthResolveMode::MINIMUM, DepthResolveMode::MAXIMUM}) {
            const auto graph = BuildMsaaDepthResolveGraph(400u + static_cast<uint64_t>(mode), *backend, solidShader, resolved, mode);
            ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(AnalyzeFrameGraph(*graph)));
            const auto slot = std::get<BackendFrameSlot>(ctx->BeginSlot());
            const auto comp = ctx->Compile(slot, graph);
            ASSERT_TRUE(std::holds_alternative<FrameError>(comp));
            EXPECT_EQ(std::get<FrameError>(comp).code, FrameErrorCode::UNSUPPORTED);
            (void)ctx->Discard(slot);
        }

        ctx.reset();
        (void)backend->DestroyImage(resolved);
        (void)backend->DestroyShader(solidShader);
        backend->WaitIdle();
    }

    // Case B: VulkanConfig::allowDepthStencilResolve = false.
    {
        Instance::Descriptor desc{};
        desc.appName                         = "BlindVkDepthResolveConfigDisable";
        desc.engineName                      = "SkyEngine";
        desc.enableDebugLayer                = true;
        desc.api                             = API::VULKAN;
        desc.vulkan.allowDepthStencilResolve = false;
        auto acquired                        = Instance::Get()->Acquire(desc);
        if (std::holds_alternative<GpuError>(acquired)) {
            GTEST_SKIP() << "Vulkan adapter unavailable";
        }
        auto session = std::move(std::get<std::unique_ptr<Instance::DeviceSession>>(acquired));
        auto bkRes   = session->GetDevice()->CreateRenderBackend({});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(bkRes));
        auto backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(bkRes));
        EXPECT_FALSE(backend->GetCapabilities().supportsDepthStencilResolve);
    }
}

TEST(DescriptorsAndCapabilityTierBlindTest, NativeVulkan12FallbackTierFullExecutionSuite)
{
    Instance::Descriptor desc{};
    desc.appName                            = "BlindVulkan12FallbackSuite";
    desc.engineName                         = "SkyEngine";
    desc.enableDebugLayer                   = true;
    desc.api                                = API::VULKAN;
    desc.vulkan.dynamicRendering            = false;
    desc.vulkan.allowSynchronization2       = false;
    desc.vulkan.allowDescriptorIndexing     = false;
    desc.vulkan.allowDepthStencilResolve    = false;
    desc.vulkan.allowDedicatedTransferQueue = false;

    auto acquired = Instance::Get()->Acquire(desc);
    if (std::holds_alternative<GpuError>(acquired)) {
        GTEST_SKIP() << "Vulkan adapter unavailable for Vulkan 1.2 fallback tier test";
    }
    auto session = std::move(std::get<std::unique_ptr<Instance::DeviceSession>>(acquired));
    ASSERT_NE(session, nullptr);
    ASSERT_NE(session->GetDevice(), nullptr);

    RenderBackendInit init{};
    init.transientAliasingMode = TransientAliasingMode::HEAP;
    auto bkRes                 = session->GetDevice()->CreateRenderBackend(init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(bkRes))
        << (std::holds_alternative<FrameError>(bkRes) ? std::get<FrameError>(bkRes).message : "unknown");
    auto backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(bkRes));

    // Verify downgraded capability flags match forced Vulkan 1.2 fallback settings.
    const auto &caps = backend->GetCapabilities();
    EXPECT_FALSE(caps.supportsDepthStencilResolve);
    EXPECT_FALSE(caps.supportsTransferQueue);
    EXPECT_EQ(caps.bindless, BindlessCapability::NONE);

    auto ctx = CreateTestContext(*backend, 2u);
    ASSERT_NE(ctx, nullptr);

    const ShaderHandle solidShader   = CreateNativeRasterShader(*backend, kSolidQuadSource);
    const ShaderHandle computeShader = CreateNativeComputeShader(*backend, kComputeAddSource);
    const ShaderHandle tbdrShader    = CreateNativeRasterShader(*backend, kTbdrDepthInputSource);
    ASSERT_TRUE(solidShader.IsValid() && computeShader.IsValid() && tbdrShader.IsValid());

    // 1. Raster pass + readback.
    {
        BackendImageDesc outDesc{};
        outDesc.imageType = ImageType::IMAGE_2D;
        outDesc.format    = PixelFormat::RGBA8_UNORM;
        outDesc.extent    = Extent3D{16u, 16u, 1u};
        outDesc.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
        const auto outImg = std::get<ImageHandle>(backend->CreateImage(outDesc));
        ASSERT_TRUE(outImg.IsValid());

        FrameGraphData data{};
        data.shaders.push_back(GraphShaderMetadata{solidShader, backend->GetShaderReflection(solidShader)});
        FrameGraphImage outDecl{};
        outDecl.image      = outImg;
        outDecl.descriptor = ToImageDescriptor(outDesc);
        outDecl.initial    = ImageLayout::UNDEFINED;
        outDecl.final      = ImageLayout::TRANSFER_SRC;
        data.images.push_back(outDecl);

        FrameRasterPass pass{};
        pass.color      = GraphImageHandle{7001u, 0u};
        pass.load       = LoadOp::CLEAR;
        pass.store      = StoreOp::STORE;
        pass.sideEffect = true;
        RasterDraw draw{};
        draw.shader                = solidShader;
        draw.command.vertexCount   = 3u;
        draw.command.instanceCount = 1u;
        pass.draws.push_back(std::move(draw));
        data.passes.emplace_back(std::move(pass));
        data.imageExports.push_back(GraphImageHandle{7001u, 0u});

        ReadbackRequest rb{};
        rb.requestId = 1u;
        rb.kind      = ReadbackKind::IMAGE;
        rb.image     = outImg;
        rb.subRange  = ImageSubRange{0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
        rb.extent    = outDesc.extent;
        const std::array<ReadbackRequest, 1> rbs{rb};
        const auto comp = RunFrameAndWait(*ctx, std::make_shared<const FrozenFrameGraph>(7001u, std::move(data)), rbs);
        ASSERT_EQ(comp.status, FrameCompletionStatus::COMPLETE);
        const auto readbacks = ctx->ConsumeReadbacks();
        ASSERT_EQ(readbacks.size(), 1u);
        ASSERT_TRUE(readbacks[0].succeeded);
        ASSERT_GE(readbacks[0].payload.size(), 4u);
        EXPECT_NEAR(readbacks[0].payload[0], 64, 2);
        EXPECT_NEAR(readbacks[0].payload[1], 128, 2);
        EXPECT_NEAR(readbacks[0].payload[2], 191, 2);
        EXPECT_EQ(readbacks[0].payload[3], 255u);
        (void)backend->DestroyImage(outImg);
    }

    // 2. Compute pass + upload + readback.
    {
        constexpr uint32_t kElems = 16u;
        constexpr uint64_t kBytes = kElems * sizeof(uint32_t);
        BackendBufferDesc  bufDesc{};
        bufDesc.size  = kBytes;
        bufDesc.usage = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC;
        const auto bufA   = std::get<BufferHandle>(backend->CreateBuffer(bufDesc));
        const auto bufB   = std::get<BufferHandle>(backend->CreateBuffer(bufDesc));
        const auto bufOut = std::get<BufferHandle>(backend->CreateBuffer(bufDesc));

        std::array<uint32_t, kElems> aVals{};
        std::array<uint32_t, kElems> bVals{};
        for (uint32_t i = 0; i < kElems; ++i) {
            aVals[i] = 10u + i;
            bVals[i] = 100u + i * 2u;
        }
        std::vector<uint8_t> aBytes(kBytes);
        std::vector<uint8_t> bBytes(kBytes);
        std::memcpy(aBytes.data(), aVals.data(), kBytes);
        std::memcpy(bBytes.data(), bVals.data(), kBytes);
        ASSERT_TRUE(UploadBufferBytes(*backend, bufA, aBytes));
        ASSERT_TRUE(UploadBufferBytes(*backend, bufB, bBytes));

        FrameGraphData data{};
        data.shaders.push_back(GraphShaderMetadata{computeShader, backend->GetShaderReflection(computeShader)});
        auto addBuf = [&](BufferHandle h, bool initFlag) -> GraphBufferHandle {
            FrameGraphBuffer d{};
            d.buffer      = h;
            d.usage       = bufDesc.usage;
            d.size        = kBytes;
            d.initial     = CopyBufferState::COMMON;
            d.final       = CopyBufferState::COMMON;
            d.initialized = initFlag;
            const uint32_t idx = static_cast<uint32_t>(data.buffers.size());
            data.buffers.push_back(d);
            return GraphBufferHandle{7002u, idx};
        };
        const auto hA   = addBuf(bufA, true);
        const auto hB   = addBuf(bufB, true);
        const auto hOut = addBuf(bufOut, false);

        FrameComputePass cp{};
        cp.shader     = computeShader;
        cp.dispatch   = CmdDispatch{kElems, 1u, 1u};
        cp.sideEffect = true;
        ComputeBindingDraft draft{};
        draft.buffers.push_back(FrameBufferBinding{0u, 0u, RasterBufferRange{hA, 0u, kBytes}, 0u, FrameAccessMode::READ});
        draft.buffers.push_back(FrameBufferBinding{0u, 1u, RasterBufferRange{hB, 0u, kBytes}, 0u, FrameAccessMode::READ});
        draft.buffers.push_back(FrameBufferBinding{0u, 2u, RasterBufferRange{hOut, 0u, kBytes}, 0u, FrameAccessMode::WRITE});
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(cp, std::move(draft))));
        data.passes.emplace_back(std::move(cp));
        data.exports.push_back(GraphBufferExport{hOut, 0u, kBytes});

        ReadbackRequest rb{};
        rb.requestId = 2u;
        rb.kind      = ReadbackKind::BUFFER;
        rb.buffer    = bufOut;
        rb.size      = kBytes;
        const std::array<ReadbackRequest, 1> rbs{rb};
        const auto comp = RunFrameAndWait(*ctx, std::make_shared<const FrozenFrameGraph>(7002u, std::move(data)), rbs);
        ASSERT_EQ(comp.status, FrameCompletionStatus::COMPLETE);
        const auto readbacks = ctx->ConsumeReadbacks();
        ASSERT_EQ(readbacks.size(), 1u);
        ASSERT_TRUE(readbacks[0].succeeded);
        ASSERT_EQ(readbacks[0].payload.size(), kBytes);
        std::array<uint32_t, kElems> got{};
        std::memcpy(got.data(), readbacks[0].payload.data(), kBytes);
        for (uint32_t i = 0; i < kElems; ++i) {
            EXPECT_EQ(got[i], aVals[i] + bVals[i]);
        }

        (void)backend->DestroyBuffer(bufA);
        (void)backend->DestroyBuffer(bufB);
        (void)backend->DestroyBuffer(bufOut);
    }

    // 3. Color MSAA X4 resolve on RenderPass1.
    {
        BackendImageDesc resDesc{};
        resDesc.imageType = ImageType::IMAGE_2D;
        resDesc.format    = PixelFormat::RGBA8_UNORM;
        resDesc.extent    = Extent3D{16u, 16u, 1u};
        resDesc.samples   = SampleCount::X1;
        resDesc.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
        const auto resImg = std::get<ImageHandle>(backend->CreateImage(resDesc));
        ASSERT_TRUE(resImg.IsValid());

        FrameGraphData data{};
        data.shaders.push_back(GraphShaderMetadata{solidShader, backend->GetShaderReflection(solidShader)});
        FrameGraphImage msaaDecl{};
        msaaDecl.transient              = true;
        msaaDecl.initial                = ImageLayout::UNDEFINED;
        msaaDecl.final                  = ImageLayout::GENERAL;
        msaaDecl.descriptor.imageType   = ImageType::IMAGE_2D;
        msaaDecl.descriptor.format      = PixelFormat::RGBA8_UNORM;
        msaaDecl.descriptor.extent      = resDesc.extent;
        msaaDecl.descriptor.mipLevels   = 1u;
        msaaDecl.descriptor.arrayLayers = 1u;
        msaaDecl.descriptor.samples     = SampleCount::X4;
        msaaDecl.descriptor.usage       = ImageUsageFlagBit::RENDER_TARGET;
        data.images.push_back(msaaDecl);

        FrameGraphImage resDecl{};
        resDecl.image      = resImg;
        resDecl.descriptor = ToImageDescriptor(resDesc);
        resDecl.initial    = ImageLayout::UNDEFINED;
        resDecl.final      = ImageLayout::TRANSFER_SRC;
        data.images.push_back(resDecl);

        FrameRasterPass pass{};
        pass.color        = GraphImageHandle{7003u, 0u};
        pass.load         = LoadOp::CLEAR;
        pass.store        = StoreOp::DONT_CARE;
        pass.colorResolve = RasterColorResolve{GraphImageHandle{7003u, 1u}, {}};
        pass.sideEffect   = true;
        RasterDraw draw{};
        draw.shader                = solidShader;
        draw.command.vertexCount   = 3u;
        draw.command.instanceCount = 1u;
        pass.draws.push_back(std::move(draw));
        data.passes.emplace_back(std::move(pass));
        data.imageExports.push_back(GraphImageHandle{7003u, 1u});

        ReadbackRequest rb{};
        rb.requestId = 3u;
        rb.kind      = ReadbackKind::IMAGE;
        rb.image     = resImg;
        rb.subRange  = ImageSubRange{0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
        rb.extent    = resDesc.extent;
        const std::array<ReadbackRequest, 1> rbs{rb};
        const auto comp = RunFrameAndWait(*ctx, std::make_shared<const FrozenFrameGraph>(7003u, std::move(data)), rbs);
        ASSERT_EQ(comp.status, FrameCompletionStatus::COMPLETE);
        const auto readbacks = ctx->ConsumeReadbacks();
        ASSERT_EQ(readbacks.size(), 1u);
        ASSERT_TRUE(readbacks[0].succeeded);
        ASSERT_GE(readbacks[0].payload.size(), 4u);
        EXPECT_NEAR(readbacks[0].payload[0], 64, 2);
        EXPECT_NEAR(readbacks[0].payload[1], 128, 2);
        EXPECT_NEAR(readbacks[0].payload[2], 191, 2);
        (void)backend->DestroyImage(resImg);
    }

    // 4. TBDR 2-subpass merge + depth input attachment on Vulkan RenderPass1 (VkRenderPassInputAttachmentAspectCreateInfo).
    {
        BackendImageDesc outDesc{};
        outDesc.imageType = ImageType::IMAGE_2D;
        outDesc.format    = PixelFormat::RGBA8_UNORM;
        outDesc.extent    = Extent3D{16u, 16u, 1u};
        outDesc.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
        const auto outImg = std::get<ImageHandle>(backend->CreateImage(outDesc));
        ASSERT_TRUE(outImg.IsValid());

        const auto     tbdrRefl = backend->GetShaderReflection(tbdrShader);
        FrameGraphData data{};
        data.shaders.push_back(GraphShaderMetadata{solidShader, backend->GetShaderReflection(solidShader)});
        data.shaders.push_back(GraphShaderMetadata{tbdrShader, tbdrRefl});

        // Index 0: transient albedo (color + input attachment).
        FrameGraphImage albedoDecl{};
        albedoDecl.transient              = true;
        albedoDecl.initial                = ImageLayout::UNDEFINED;
        albedoDecl.final                  = ImageLayout::GENERAL;
        albedoDecl.descriptor.imageType   = ImageType::IMAGE_2D;
        albedoDecl.descriptor.format      = PixelFormat::RGBA8_UNORM;
        albedoDecl.descriptor.extent      = outDesc.extent;
        albedoDecl.descriptor.mipLevels   = 1u;
        albedoDecl.descriptor.arrayLayers = 1u;
        albedoDecl.descriptor.samples     = SampleCount::X1;
        albedoDecl.descriptor.usage       = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::INPUT_ATTACHMENT;
        data.images.push_back(albedoDecl);

        // Index 1: transient D32 depth (depth + input attachment).
        FrameGraphImage depthDecl{};
        depthDecl.transient              = true;
        depthDecl.initial                = ImageLayout::UNDEFINED;
        depthDecl.final                  = ImageLayout::GENERAL;
        depthDecl.descriptor.imageType   = ImageType::IMAGE_2D;
        depthDecl.descriptor.format      = PixelFormat::D32;
        depthDecl.descriptor.extent      = outDesc.extent;
        depthDecl.descriptor.mipLevels   = 1u;
        depthDecl.descriptor.arrayLayers = 1u;
        depthDecl.descriptor.samples     = SampleCount::X1;
        depthDecl.descriptor.usage       = ImageUsageFlagBit::DEPTH_STENCIL | ImageUsageFlagBit::INPUT_ATTACHMENT;
        data.images.push_back(depthDecl);

        // Index 2: exported output color.
        FrameGraphImage outDecl{};
        outDecl.image      = outImg;
        outDecl.descriptor = ToImageDescriptor(outDesc);
        outDecl.initial    = ImageLayout::UNDEFINED;
        outDecl.final      = ImageLayout::TRANSFER_SRC;
        data.images.push_back(outDecl);

        // Subpass 0: write albedo=(0.25, 0.5, 0.75, 1.0) and depth=0.5.
        FrameRasterPass gbufferPass{};
        gbufferPass.colors.push_back(RasterColorAttachment{GraphImageHandle{7004u, 0u}, LoadOp::CLEAR, StoreOp::STORE, ClearValue{0.f, 0.f, 0.f, 1.f}});
        gbufferPass.depth = RasterDepthAttachment{GraphImageHandle{7004u, 1u}, LoadOp::CLEAR, StoreOp::STORE, 1.f, {}, std::nullopt, false};
        RasterDraw gbDraw{};
        gbDraw.shader                = solidShader;
        gbDraw.command.vertexCount   = 3u;
        gbDraw.command.instanceCount = 1u;
        gbDraw.depth.test            = true;
        gbDraw.depth.write           = true;
        gbDraw.depth.compare         = CompareOp::ALWAYS;
        gbufferPass.draws.push_back(std::move(gbDraw));
        data.passes.emplace_back(std::move(gbufferPass));

        // Subpass 1: fetch albedo (slot 0) and depth (slot 1) as input attachments -> output (albedo.r, albedo.g, depth, 1.0).
        FrameRasterPass lightPass{};
        lightPass.colors.push_back(RasterColorAttachment{GraphImageHandle{7004u, 2u}, LoadOp::CLEAR, StoreOp::STORE, ClearValue{0.f, 0.f, 0.f, 1.f}});
        lightPass.inputAttachments.push_back(RasterInputAttachment{0u, GraphImageHandle{7004u, 0u}, {}});
        lightPass.inputAttachments.push_back(RasterInputAttachment{1u, GraphImageHandle{7004u, 1u}, {}});
        lightPass.sideEffect = true;

        RasterDraw ltDraw{};
        ltDraw.shader                = tbdrShader;
        ltDraw.command.vertexCount   = 3u;
        ltDraw.command.instanceCount = 1u;
        RasterBindingDraft ltDraft{};
        ltDraft.inputAttachments.push_back(RasterImageBinding{0u, 0u, GraphImageHandle{7004u, 0u}, RasterImageView{}, false});
        ltDraft.inputAttachments.push_back(RasterImageBinding{0u, 1u, GraphImageHandle{7004u, 1u}, RasterImageView{}, false});
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(ltDraw, *tbdrRefl, std::move(ltDraft))));
        lightPass.draws.push_back(std::move(ltDraw));
        data.passes.emplace_back(std::move(lightPass));
        data.imageExports.push_back(GraphImageHandle{7004u, 2u});

        const auto graph = std::make_shared<const FrozenFrameGraph>(7004u, std::move(data));
        ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(AnalyzeFrameGraph(*graph)));

        ReadbackRequest rb{};
        rb.requestId = 4u;
        rb.kind      = ReadbackKind::IMAGE;
        rb.image     = outImg;
        rb.subRange  = ImageSubRange{0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
        rb.extent    = outDesc.extent;
        const std::array<ReadbackRequest, 1> rbs{rb};
        const auto                           comp = RunFrameAndWait(*ctx, graph, rbs);
        ASSERT_EQ(comp.status, FrameCompletionStatus::COMPLETE);
        EXPECT_GE(comp.telemetry.mergedSubpasses, 1u) << "RenderPass1 must preserve TBDR subpass merging";

        const auto readbacks = ctx->ConsumeReadbacks();
        ASSERT_EQ(readbacks.size(), 1u);
        ASSERT_TRUE(readbacks[0].succeeded);
        ASSERT_GE(readbacks[0].payload.size(), 4u);
        EXPECT_NEAR(readbacks[0].payload[0], 64, 2);
        EXPECT_NEAR(readbacks[0].payload[1], 128, 2);
        EXPECT_NEAR(readbacks[0].payload[2], 128, 3);
        EXPECT_EQ(readbacks[0].payload[3], 255u);
        (void)backend->DestroyImage(outImg);
    }

    // 5. Readback edge cases (non-aligned, 12-byte format, context-tracked fallback, TRANSFER_SRC check, overflow).
    RunReadbackEdgeCases(*backend, *ctx);

    // 6. Depth resolve under Vulkan 1.1 RP1 MUST fail compile with UNSUPPORTED.
    {
        BackendImageDesc depthDesc{};
        depthDesc.imageType = ImageType::IMAGE_2D;
        depthDesc.format    = PixelFormat::D32;
        depthDesc.extent    = Extent3D{16u, 16u, 1u};
        depthDesc.usage     = ImageUsageFlagBit::DEPTH_STENCIL | ImageUsageFlagBit::TRANSFER_SRC;
        const auto resolved = std::get<ImageHandle>(backend->CreateImage(depthDesc));
        const auto graph    = BuildMsaaDepthResolveGraph(7005u, *backend, solidShader, resolved, DepthResolveMode::MINIMUM);
        const auto slot     = std::get<BackendFrameSlot>(ctx->BeginSlot());
        const auto comp     = ctx->Compile(slot, graph);
        ASSERT_TRUE(std::holds_alternative<FrameError>(comp));
        EXPECT_EQ(std::get<FrameError>(comp).code, FrameErrorCode::UNSUPPORTED);
        (void)ctx->Discard(slot);
        (void)backend->DestroyImage(resolved);
    }

    ctx->WaitIdle();
    ctx.reset();
    (void)backend->DestroyShader(solidShader);
    (void)backend->DestroyShader(computeShader);
    (void)backend->DestroyShader(tbdrShader);
    backend->WaitIdle();
}

TEST(DescriptorsAndCapabilityTierBlindTest, NativeVulkanSteadyState100FramesBindingGroupCacheAndSamplerLru)
{
    Instance::Descriptor desc{};
    desc.appName          = "BlindVkSteadyStateCache";
    desc.engineName       = "SkyEngine";
    desc.enableDebugLayer = true;
    desc.api              = API::VULKAN;

    auto acquired = Instance::Get()->Acquire(desc);
    if (std::holds_alternative<GpuError>(acquired)) {
        GTEST_SKIP() << "Vulkan adapter unavailable";
    }
    auto session = std::move(std::get<std::unique_ptr<Instance::DeviceSession>>(acquired));

    RenderBackendInit init{};
    auto bkRes          = session->GetDevice()->CreateRenderBackend(init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(bkRes));
    auto backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(bkRes));
    auto ctx     = CreateTestContext(*backend, 2u);
    ASSERT_NE(ctx, nullptr);

    const ShaderHandle matShader = CreateNativeRasterShader(*backend, kMaterialTexSource);
    const ShaderHandle lruShader = CreateNativeRasterShader(*backend, kFourSamplerLruSource);
    ASSERT_TRUE(matShader.IsValid() && lruShader.IsValid());

    RunSteadyStateCacheAndSamplerLruSuite(*backend, *ctx, matShader, lruShader, true);

    ctx.reset();
    (void)backend->DestroyShader(matShader);
    (void)backend->DestroyShader(lruShader);
    backend->WaitIdle();
}

#if defined(SKY_PLATFORM_WINDOWS)
TEST(DescriptorsAndCapabilityTierBlindTest, NativeDx12ForcedFallbackSuite)
{
    Instance::Descriptor desc{};
    desc.appName          = "BlindDx12ForcedFallback";
    desc.engineName       = "SkyEngine";
    desc.enableDebugLayer = true;
    desc.api              = API::DX12;

    auto acquired = Instance::Get()->Acquire(desc);
    if (std::holds_alternative<GpuError>(acquired)) {
        GTEST_SKIP() << "DX12 adapter unavailable";
    }
    auto session = std::move(std::get<std::unique_ptr<Instance::DeviceSession>>(acquired));

    RenderBackendInit init{};
    init.forceDisableBindless            = true;
    init.forceDisableDepthStencilResolve = true;
    init.uploadQueuePolicy               = UploadQueuePolicy::FORCE_GRAPHICS;
    auto bkRes                           = session->GetDevice()->CreateRenderBackend(init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(bkRes))
        << (std::holds_alternative<FrameError>(bkRes) ? std::get<FrameError>(bkRes).message : "unknown");
    auto backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(bkRes));

    // Verify forced fallback capabilities and fail-closed Bindless registration.
    EXPECT_EQ(backend->GetCapabilities().bindless, BindlessCapability::NONE);
    EXPECT_FALSE(backend->GetCapabilities().supportsDepthStencilResolve);

    BackendBufferDesc testBufDesc{};
    testBufDesc.size  = 256u;
    testBufDesc.usage = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC;
    const auto testBuf = std::get<BufferHandle>(backend->CreateBuffer(testBufDesc));
    const auto blFail  = backend->RegisterBindlessBuffer(testBuf, BindlessResourceKind::STORAGE_BUFFER);
    ASSERT_TRUE(std::holds_alternative<FrameError>(blFail));
    EXPECT_EQ(std::get<FrameError>(blFail).code, FrameErrorCode::UNSUPPORTED);
    (void)backend->DestroyBuffer(testBuf);

    auto ctx = CreateTestContext(*backend, 2u);
    ASSERT_NE(ctx, nullptr);

    const ShaderHandle solidShader   = CreateNativeRasterShader(*backend, kSolidQuadSource);
    const ShaderHandle computeShader = CreateNativeComputeShader(*backend, kComputeAddSource);
    ASSERT_TRUE(solidShader.IsValid() && computeShader.IsValid());

    // 1. Raster pass + readback.
    {
        BackendImageDesc outDesc{};
        outDesc.imageType = ImageType::IMAGE_2D;
        outDesc.format    = PixelFormat::RGBA8_UNORM;
        outDesc.extent    = Extent3D{16u, 16u, 1u};
        outDesc.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
        const auto outImg = std::get<ImageHandle>(backend->CreateImage(outDesc));

        FrameGraphData data{};
        data.shaders.push_back(GraphShaderMetadata{solidShader, backend->GetShaderReflection(solidShader)});
        FrameGraphImage outDecl{};
        outDecl.image      = outImg;
        outDecl.descriptor = ToImageDescriptor(outDesc);
        outDecl.initial    = ImageLayout::UNDEFINED;
        outDecl.final      = ImageLayout::TRANSFER_SRC;
        data.images.push_back(outDecl);

        FrameRasterPass pass{};
        pass.color      = GraphImageHandle{8001u, 0u};
        pass.load       = LoadOp::CLEAR;
        pass.store      = StoreOp::STORE;
        pass.sideEffect = true;
        RasterDraw draw{};
        draw.shader                = solidShader;
        draw.command.vertexCount   = 3u;
        draw.command.instanceCount = 1u;
        pass.draws.push_back(std::move(draw));
        data.passes.emplace_back(std::move(pass));
        data.imageExports.push_back(GraphImageHandle{8001u, 0u});

        ReadbackRequest rb{};
        rb.requestId = 1u;
        rb.kind      = ReadbackKind::IMAGE;
        rb.image     = outImg;
        rb.subRange  = ImageSubRange{0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
        rb.extent    = outDesc.extent;
        const std::array<ReadbackRequest, 1> rbs{rb};
        const auto comp = RunFrameAndWait(*ctx, std::make_shared<const FrozenFrameGraph>(8001u, std::move(data)), rbs);
        ASSERT_EQ(comp.status, FrameCompletionStatus::COMPLETE);
        const auto readbacks = ctx->ConsumeReadbacks();
        ASSERT_EQ(readbacks.size(), 1u);
        ASSERT_TRUE(readbacks[0].succeeded);
        EXPECT_NEAR(readbacks[0].payload[0], 64, 2);
        EXPECT_NEAR(readbacks[0].payload[1], 128, 2);
        EXPECT_NEAR(readbacks[0].payload[2], 191, 2);
        (void)backend->DestroyImage(outImg);
    }

    // 2. Compute pass + FORCE_GRAPHICS uploads + readback.
    {
        constexpr uint32_t kElems = 16u;
        constexpr uint64_t kBytes = kElems * sizeof(uint32_t);
        BackendBufferDesc  bufDesc{};
        bufDesc.size  = kBytes;
        bufDesc.usage = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC;
        const auto bufA   = std::get<BufferHandle>(backend->CreateBuffer(bufDesc));
        const auto bufB   = std::get<BufferHandle>(backend->CreateBuffer(bufDesc));
        const auto bufOut = std::get<BufferHandle>(backend->CreateBuffer(bufDesc));

        std::array<uint32_t, kElems> aVals{};
        std::array<uint32_t, kElems> bVals{};
        for (uint32_t i = 0; i < kElems; ++i) {
            aVals[i] = 5u + i;
            bVals[i] = 50u + i * 3u;
        }
        std::vector<uint8_t> aBytes(kBytes);
        std::vector<uint8_t> bBytes(kBytes);
        std::memcpy(aBytes.data(), aVals.data(), kBytes);
        std::memcpy(bBytes.data(), bVals.data(), kBytes);
        ASSERT_TRUE(UploadBufferBytes(*backend, bufA, aBytes));
        ASSERT_TRUE(UploadBufferBytes(*backend, bufB, bBytes));

        FrameGraphData data{};
        data.shaders.push_back(GraphShaderMetadata{computeShader, backend->GetShaderReflection(computeShader)});
        auto addBuf = [&](BufferHandle h, bool initFlag) -> GraphBufferHandle {
            FrameGraphBuffer d{};
            d.buffer      = h;
            d.usage       = bufDesc.usage;
            d.size        = kBytes;
            d.initial     = CopyBufferState::COMMON;
            d.final       = CopyBufferState::COMMON;
            d.initialized = initFlag;
            const uint32_t idx = static_cast<uint32_t>(data.buffers.size());
            data.buffers.push_back(d);
            return GraphBufferHandle{8002u, idx};
        };
        const auto hA   = addBuf(bufA, true);
        const auto hB   = addBuf(bufB, true);
        const auto hOut = addBuf(bufOut, false);

        FrameComputePass cp{};
        cp.shader     = computeShader;
        cp.dispatch   = CmdDispatch{kElems, 1u, 1u};
        cp.sideEffect = true;
        ComputeBindingDraft draft{};
        draft.buffers.push_back(FrameBufferBinding{0u, 0u, RasterBufferRange{hA, 0u, kBytes}, 0u, FrameAccessMode::READ});
        draft.buffers.push_back(FrameBufferBinding{0u, 1u, RasterBufferRange{hB, 0u, kBytes}, 0u, FrameAccessMode::READ});
        draft.buffers.push_back(FrameBufferBinding{0u, 2u, RasterBufferRange{hOut, 0u, kBytes}, 0u, FrameAccessMode::WRITE});
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(cp, std::move(draft))));
        data.passes.emplace_back(std::move(cp));
        data.exports.push_back(GraphBufferExport{hOut, 0u, kBytes});

        ReadbackRequest rb{};
        rb.requestId = 2u;
        rb.kind      = ReadbackKind::BUFFER;
        rb.buffer    = bufOut;
        rb.size      = kBytes;
        const std::array<ReadbackRequest, 1> rbs{rb};
        const auto comp = RunFrameAndWait(*ctx, std::make_shared<const FrozenFrameGraph>(8002u, std::move(data)), rbs);
        ASSERT_EQ(comp.status, FrameCompletionStatus::COMPLETE);
        const auto readbacks = ctx->ConsumeReadbacks();
        ASSERT_EQ(readbacks.size(), 1u);
        ASSERT_TRUE(readbacks[0].succeeded);
        std::array<uint32_t, kElems> got{};
        std::memcpy(got.data(), readbacks[0].payload.data(), kBytes);
        for (uint32_t i = 0; i < kElems; ++i) {
            EXPECT_EQ(got[i], aVals[i] + bVals[i]);
        }

        (void)backend->DestroyBuffer(bufA);
        (void)backend->DestroyBuffer(bufB);
        (void)backend->DestroyBuffer(bufOut);
    }

    // 3. Readback edge cases.
    RunReadbackEdgeCases(*backend, *ctx);

    // 4. Depth resolve MUST fail compile with FrameErrorCode::UNSUPPORTED.
    {
        BackendImageDesc depthDesc{};
        depthDesc.imageType = ImageType::IMAGE_2D;
        depthDesc.format    = PixelFormat::D32;
        depthDesc.extent    = Extent3D{16u, 16u, 1u};
        depthDesc.usage     = ImageUsageFlagBit::DEPTH_STENCIL | ImageUsageFlagBit::TRANSFER_SRC;
        const auto resolved = std::get<ImageHandle>(backend->CreateImage(depthDesc));
        for (const DepthResolveMode mode : {DepthResolveMode::MINIMUM, DepthResolveMode::MAXIMUM}) {
            const auto graph = BuildMsaaDepthResolveGraph(8010u + static_cast<uint64_t>(mode), *backend, solidShader, resolved, mode);
            ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(AnalyzeFrameGraph(*graph)));
            const auto slot = std::get<BackendFrameSlot>(ctx->BeginSlot());
            const auto comp = ctx->Compile(slot, graph);
            ASSERT_TRUE(std::holds_alternative<FrameError>(comp));
            EXPECT_EQ(std::get<FrameError>(comp).code, FrameErrorCode::UNSUPPORTED);
            (void)ctx->Discard(slot);
        }
        (void)backend->DestroyImage(resolved);
    }

    ctx->WaitIdle();
    ctx.reset();
    (void)backend->DestroyShader(solidShader);
    (void)backend->DestroyShader(computeShader);
    backend->WaitIdle();
}

TEST(DescriptorsAndCapabilityTierBlindTest, NativeDx12SteadyState100FramesBindingGroupCacheAndSamplerLru)
{
    Instance::Descriptor desc{};
    desc.appName          = "BlindDx12SteadyStateCache";
    desc.engineName       = "SkyEngine";
    desc.enableDebugLayer = true;
    desc.api              = API::DX12;

    auto acquired = Instance::Get()->Acquire(desc);
    if (std::holds_alternative<GpuError>(acquired)) {
        GTEST_SKIP() << "DX12 adapter unavailable";
    }
    auto session = std::move(std::get<std::unique_ptr<Instance::DeviceSession>>(acquired));

    RenderBackendInit init{};
    init.persistentSamplerTableDescriptors = 512u;
    auto bkRes                             = session->GetDevice()->CreateRenderBackend(init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(bkRes));
    auto backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(bkRes));
    FrameContextInit fcInit{};
    fcInit.inflightFrames              = 2u;
    fcInit.transientSamplerDescriptors = 512u;
    auto ctxRes                        = backend->CreateFrameContext(fcInit);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes));
    auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxRes));
    ASSERT_NE(ctx, nullptr);

    const ShaderHandle matShader = CreateNativeRasterShader(*backend, kMaterialTexSource);
    const ShaderHandle lruShader = CreateNativeRasterShader(*backend, kFourSamplerLruSource);
    ASSERT_TRUE(matShader.IsValid() && lruShader.IsValid());

    RunSteadyStateCacheAndSamplerLruSuite(*backend, *ctx, matShader, lruShader, true);

    ctx.reset();
    (void)backend->DestroyShader(matShader);
    (void)backend->DestroyShader(lruShader);
    backend->WaitIdle();
}
#endif

int main(int argc, char **argv)
{
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
