#pragma once

#include "graph/FrameGraphBuilder.h"

#include "prepare/ScenePrepareScheduler.h"
#include <VulkanCommandPool.h>
#include <VulkanDevice.h>
#include <array>
#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/backend/RenderWorkerContext.h>
#include <aurora/rdg/FrameBindings.h>
#include <aurora/rhi/Instance.h>
#include <aurora/shader/ShaderBuild.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderResolver.h>
#include <chrono>
#include <core/async/ThreadPool.h>
#include <cstring>
#include <functional>
#include <gtest/gtest.h>
#include <mutex>
#include <thread>
#include <unordered_map>

using namespace sky;
using namespace sky::aurora;
using namespace std::chrono_literals;

namespace sky::aurora::gputest {
    // Process-wide shared devices (VK Dynamic, VK RenderPass2, DX12) and GPU shader artifact cache (defined in GpuTestMain.cpp).
    Device *AcquireSharedDevice(API api, bool dynamicRendering = true);
    void    ReleaseSharedDevice(Device *device, bool checkDx12Errors = true);
    void    ShutdownSharedDevices();

    std::shared_ptr<const ShaderStageArtifact> CompileCachedGpuArtifact(ShaderTarget       target,
                                                                        const std::string &source,
                                                                        ShaderStageFlagBit stage,
                                                                        const char        *entry,
                                                                        std::string       &error);

    // Avoids Windows 15.6ms sleep_for(1ms) quantization during fast GPU completion waits.
    inline void PollWait(std::chrono::steady_clock::time_point start) noexcept
    {
        if (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(5)) {
            std::this_thread::yield();
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
} // namespace sky::aurora::gputest

namespace {
    constexpr const char *kGpuResourceAttributes   = R"(
[__AttributeUsage(_AttributeTargets.Var)]
struct AuroraResourceAttribute { int logicalSet; int logicalBinding; string owner; };
[__AttributeUsage(_AttributeTargets.Var)]
struct AuroraFieldAttribute { string path; };
)";
    constexpr const char *kGpuFullscreenSource     = R"(
float4 VSMain(uint i : SV_VertexID) : SV_Position {
    float2 positions[3] = {float2(-1,-1), float2(-1,3), float2(3,-1)};
    return float4(positions[i], 0, 1);
}
float4 Red() : SV_Target { return float4(1,0,0,1); }
float4 Green() : SV_Target { return float4(0,1,0,1); }
)";
    constexpr const char *kGpuComputeSource        = R"(
[AuroraResource(0,0,"fixture/compute")] [[vk::binding(0,0)]] RWStructuredBuffer<uint> data : register(u0);
[numthreads(1,1,1)] void CSMain(uint3 id : SV_DispatchThreadID) { data[id.x] = id.x + 7; }
[numthreads(1,1,1)] void Accumulate(uint3 id : SV_DispatchThreadID) { data[id.x] += 100; }
)";
    constexpr const char *kGpuComputeImageSource   = R"(
[AuroraResource(0,0,"fixture/image")] [[vk::binding(0,0)]] RWTexture2D<float4> outputImage : register(u0);
[numthreads(1,1,1)] void CSMain(uint3 id : SV_DispatchThreadID) { outputImage[id.xy] = float4(0,1,0,1); }
)";
    constexpr const char *kGpuSampleSource         = R"(
[AuroraResource(0,0,"fixture/sample")] [[vk::binding(0,0)]] Texture2D<float4> sourceTex : register(t0);
[AuroraResource(0,1,"fixture/sample")] [[vk::binding(1,0)]] SamplerState sourceSampler : register(s1);
float4 VSMain(uint i : SV_VertexID) : SV_Position {
    float2 positions[3] = {float2(-1,-1), float2(-1,3), float2(3,-1)};
    return float4(positions[i], 0, 1);
}
float4 PSMain(float4 position : SV_Position) : SV_Target { return sourceTex.Sample(sourceSampler, position.xy / 8.0); }
)";
    constexpr const char *kGpuComputeSampleSource  = R"(
[AuroraResource(0,0,"fixture/compute-sample")] [[vk::binding(0,0)]] Texture2D<float4> sourceImage : register(t0);
[AuroraResource(0,1,"fixture/compute-sample")] [[vk::binding(1,0)]] SamplerState sourceSampler : register(s1);
[AuroraResource(1,0,"fixture/compute-sample")] [[vk::binding(0,1)]] RWStructuredBuffer<uint> values : register(u0, space1);
[numthreads(1,1,1)] void CSMain(uint3 id : SV_DispatchThreadID) {
    values[0] = uint(sourceImage.SampleLevel(sourceSampler, float2(0.5), 0).g * 255);
}
)";
    constexpr const char *kGpuStorageReadSource    = R"(
[AuroraResource(0,0,"fixture/storage-read")] [[vk::binding(0,0)]] RWTexture2D<float4> image : register(u0);
[AuroraResource(0,1,"fixture/storage-read")] [[vk::binding(1,0)]] RWStructuredBuffer<uint> outputData : register(u1);
[AuroraResource(0,2,"fixture/storage-read")] [[vk::binding(2,0)]] StructuredBuffer<uint> inputData : register(t2);
[numthreads(1,1,1)] void CSMain(uint3 id : SV_DispatchThreadID) {
    outputData[id.x] = inputData[id.x] + uint(image[int2(0,0)].g * 255);
}
)";
    constexpr const char *kGpuRasterStorageSource  = R"(
[AuroraResource(0,0,"fixture/raster-storage")] [[vk::binding(0,0)]] StructuredBuffer<uint> palette : register(t0);
struct Input { uint4 value : COLOR; uint id : SV_VertexID; };
struct Varying { float4 position : SV_Position; float value : TEXCOORD0; };
Varying VSMain(Input input) {
    float2 positions[3] = {float2(-1,-1), float2(-1,3), float2(3,-1)};
    Varying output;
    output.position = float4(positions[input.id], 0, 1);
    output.value = float(input.value.x - input.id + palette[1]);
    return output;
}
float4 PSMain(Varying input) : SV_Target {
    return abs(input.value - float(palette[0] + palette[1])) < 0.1 ? float4(0,1,0,1) : float4(1,0,0,1);
}
)";
    constexpr const char *kGpuComputeUniformSource = R"(
struct First { [AuroraField("first")] uint first; };
struct Second { [AuroraField("second")] uint second; };
[AuroraResource(0,1,"fixture/uniform")] [[vk::binding(1,0)]] ConstantBuffer<First> first : register(b1);
[AuroraResource(0,3,"fixture/uniform")] [[vk::binding(3,0)]] ConstantBuffer<Second> second : register(b3);
[AuroraResource(1,0,"fixture/uniform")] [[vk::binding(0,1)]] RWStructuredBuffer<uint> values : register(u0, space1);
[numthreads(1,1,1)] void CSMain(uint3 id : SV_DispatchThreadID) {
    values[id.x] = first.first + 10 * second.second + id.x;
}
)";
    constexpr const char *kGpuAllocationSource     = R"(
[AuroraResource(0,0,"fixture/allocation")] [[vk::binding(0,0)]] Texture2D<float4> image;
[AuroraResource(1,0,"fixture/allocation")] [[vk::binding(0,1)]] SamplerState sampler;
float4 VSMain(uint i : SV_VertexID) : SV_Position {
    float2 positions[3] = {float2(-1,-1), float2(-1,3), float2(3,-1)};
    return float4(positions[i], 0, 1);
}
float4 PSMain(float4 position : SV_Position) : SV_Target { return image.Sample(sampler, position.xy / 8.0); }
)";
    constexpr const char *kGpuIndexedSource        = R"(
#if AURORA_TARGET_DXIL
#define INDEXED_REGISTER(slot, space) : register(slot, space)
#else
#define INDEXED_REGISTER(slot, space)
#endif
struct ViewParams { [AuroraField("offsetDepth")] float4 offsetDepth; };
struct MaterialParams { [AuroraField("tint")] float4 tint; };
struct ObjectParams { [AuroraField("scale")] float4 scale; };
[AuroraResource(0,0,"fixture/indexed")] [[vk::binding(0,0)]] ConstantBuffer<ViewParams> view INDEXED_REGISTER(b0, space0);
#if MATERIAL_BINDING == 0
[AuroraResource(1,0,"fixture/indexed")] [[vk::binding(0,1)]] ConstantBuffer<MaterialParams> material INDEXED_REGISTER(b0, space1);
#else
[AuroraResource(1,1,"fixture/indexed")] [[vk::binding(1,1)]] ConstantBuffer<MaterialParams> material INDEXED_REGISTER(b1, space1);
#endif
[AuroraResource(2,0,"fixture/indexed")] [[vk::binding(0,2)]] ConstantBuffer<ObjectParams> object INDEXED_REGISTER(b0, space2);
struct Vertex { float2 position : POSITION; float4 color : COLOR; };
struct Varying { float4 position : SV_Position; float4 color : COLOR; };
Varying VSMain(Vertex input) {
    Varying output;
    output.position = float4(input.position * object.scale.xy + view.offsetDepth.xy, view.offsetDepth.z, 1);
    output.color = input.color;
    return output;
}
float4 FSMain(Varying input) : SV_Target { return input.color * material.tint; }
)";
    constexpr const char *kGpuMrt4Source           = R"(
float4 VSMain(uint i : SV_VertexID) : SV_Position {
    float2 positions[3] = {float2(-1,-1), float2(-1,3), float2(3,-1)};
    return float4(positions[i], 0, 1);
}
struct Mrt4Out {
    float4 rt0 : SV_Target0;
    float  rt1 : SV_Target1;
    float2 rt2 : SV_Target2;
    float  rt3 : SV_Target3;
};
Mrt4Out FSMrt4() {
    Mrt4Out o;
    o.rt0 = float4(0.02, 0.5, 0.25, 1.0);
    o.rt1 = 0.625;
    o.rt2 = float2(0.25, 0.75);
    o.rt3 = 0.5;
    return o;
}
struct Mrt2Out {
    float4 rt0 : SV_Target0;
    float4 rt1 : SV_Target1;
};
Mrt2Out FSMrt2() {
    Mrt2Out o;
    o.rt0 = float4(1.0, 0.0, 0.0, 1.0);
    o.rt1 = float4(0.0, 1.0, 0.0, 1.0);
    return o;
}
)";
    constexpr const char *kGpuReadOnlyDepthSource  = R"(
[AuroraResource(0,0,"fixture/ro-depth")] [[vk::binding(0,0)]] Texture2D<float> depthTex : register(t0);
float4 VSMain(uint i : SV_VertexID) : SV_Position {
    float2 positions[3] = {float2(-1,-1), float2(-1,3), float2(3,-1)};
    return float4(positions[i], 0.5, 1);
}
float4 VSFar(uint i : SV_VertexID) : SV_Position {
    float2 positions[3] = {float2(-1,-1), float2(-1,3), float2(3,-1)};
    return float4(positions[i], 0.9, 1);
}
float4 PSMain(float4 pos : SV_Position) : SV_Target {
    float d = depthTex.Load(int3(int2(pos.xy), 0));
    return float4(d, 0.0, 1.0 - d, 1.0);
}
)";
    inline float HalfToFloat(uint16_t h) noexcept
    {
        const uint32_t sign = (uint32_t(h) & 0x8000u) << 16;
        const uint32_t exp  = (h >> 10) & 0x1Fu;
        const uint32_t mant = h & 0x3FFu;
        uint32_t       bits = sign;
        if (exp == 0) {
            if (mant != 0) {
                float v = float(mant) / 1024.f * (1.f / 16384.f);
                return sign ? -v : v;
            }
        } else if (exp == 31) {
            bits |= 0x7F800000u | (mant << 13);
        } else {
            bits |= ((exp + 112u) << 23) | (mant << 13);
        }
        float out = 0.f;
        std::memcpy(&out, &bits, sizeof(out));
        return out;
    }
    ShaderStageArtifactPtr CompileGpuArtifact(API api, const std::string &source, ShaderStageFlagBit stage, const char *entry)
    {
        const auto  target = api == API::DX12 ? ShaderTarget::DXIL : ShaderTarget::SPIRV;
        std::string error;
        const auto  artifact = sky::aurora::gputest::CompileCachedGpuArtifact(target, kGpuResourceAttributes + source, stage, entry, error);
        if (!artifact) {
            ADD_FAILURE() << error;
            return {};
        }
        return artifact;
    }
    ShaderFunctionPtr CompileGpuFunction(Device &device, const std::string &source, ShaderStageFlagBit stage, const char *entry)
    {
        const auto artifact = CompileGpuArtifact(device.GetAPI(), source, stage, entry);
        if (!artifact)
            return {};
        ShaderFunction::Descriptor function{};
        function.stage    = stage;
        function.artifact = artifact;
        return ShaderFunctionPtr(device.CreateShaderFunction(function));
    }
    ShaderHandle CompileGpuGraphicsShader(IRenderBackend                  &backend,
                                          const std::string               &source,
                                          const char                      *vsEntry,
                                          const char                      *fsEntry,
                                          std::vector<ShaderBindingPolicy> policies = {})
    {
        const auto vs = CompileGpuArtifact(backend.GetAPI(), source, ShaderStageFlagBit::VS, vsEntry);
        const auto fs = CompileGpuArtifact(backend.GetAPI(), source, ShaderStageFlagBit::FS, fsEntry);
        if (!vs || !fs)
            return {};
        BackendShaderDesc desc{};
        desc.stages          = {vs, fs};
        desc.bindingPolicies = std::move(policies);
        auto created         = backend.CreateShader(desc);
        if (const auto *err = std::get_if<FrameError>(&created)) {
            ADD_FAILURE() << "CreateShader failed: " << err->message;
            return {};
        }
        return std::get<ShaderHandle>(created);
    }
    ShaderHandle CompileGpuComputeShader(IRenderBackend                  &backend,
                                         const std::string               &source,
                                         const char                      *csEntry,
                                         std::vector<ShaderBindingPolicy> policies = {})
    {
        const auto cs = CompileGpuArtifact(backend.GetAPI(), source, ShaderStageFlagBit::CS, csEntry);
        if (!cs)
            return {};
        BackendShaderDesc desc{};
        desc.stages          = {cs};
        desc.bindingPolicies = std::move(policies);
        auto created         = backend.CreateShader(desc);
        if (const auto *err = std::get_if<FrameError>(&created)) {
            ADD_FAILURE() << "CreateShader failed: " << err->message;
            return {};
        }
        return std::get<ShaderHandle>(created);
    }
    inline std::unique_ptr<IRenderBackend> CreateTestBackend(Device &device, const RenderBackendInit &init = {})
    {
        auto created = device.CreateRenderBackend(init);
        if (auto *ptr = std::get_if<std::unique_ptr<IRenderBackend>>(&created))
            return std::move(*ptr);
        return {};
    }
    inline FrameContextInit ToFrameContextInit(const RenderBackendInit &init) noexcept
    {
        FrameContextInit fcInit{};
        fcInit.inflightFrames               = init.inflightFrames;
        fcInit.maxRecordingsPerSlot         = init.maxRecordingsPerSlot;
        fcInit.transientResourceDescriptors = init.resourceDescriptors;
        fcInit.transientSamplerDescriptors  = init.samplerDescriptors;
        fcInit.descriptorSets               = init.descriptorSets;
        fcInit.renderTargets                = init.renderTargets;
        fcInit.uploadRingBytes              = init.uploadPageBytes;
        fcInit.maxUploadBytes               = init.maxUploadBytes;
        fcInit.trackedResources             = init.trackedResources;
        fcInit.trackedImageSubresources     = init.trackedImageSubresources;
        fcInit.gpuProfiling                 = init.gpuProfiling;
        return fcInit;
    }
    inline std::unique_ptr<IFrameContext> CreateTestFrameContext(IRenderBackend &backend, const FrameContextInit &init = {})
    {
        auto created = backend.CreateFrameContext(init);
        if (const auto *err = std::get_if<FrameError>(&created)) {
            ADD_FAILURE() << "CreateFrameContext failed: " << err->message;
            return {};
        }
        auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(created));
        if (!ctx) {
            ADD_FAILURE() << "CreateFrameContext returned null frame context";
        }
        return ctx;
    }
    inline std::unique_ptr<IFrameContext> CreateTestFrameContext(IRenderBackend &backend, const RenderBackendInit &init)
    {
        return CreateTestFrameContext(backend, ToFrameContextInit(init));
    }
    inline void ResetTestFrameContext(std::unique_ptr<IFrameContext> &ctx) noexcept
    {
        if (!ctx) {
            return;
        }
        ctx->WaitIdle();
        ctx.reset();
    }
    class TestRenderWorkerPool final {
    public:
        static std::variant<FrameError, std::unique_ptr<TestRenderWorkerPool>> Create(uint32_t workerCount, uint64_t generation = 1)
        {
            if (workerCount == 0u || generation == 0u) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "TestRenderWorkerPool requires nonzero workerCount and generation"};
            }
            auto holder = std::unique_ptr<TestRenderWorkerPool>(new TestRenderWorkerPool());
            holder->contexts.resize(workerCount, nullptr);
            holder->pool = std::make_unique<sky::ThreadPool>(workerCount, [&holder](uint32_t index) -> sky::ThreadContext * {
                auto *ctx               = new RenderWorkerContext();
                holder->contexts[index] = ctx;
                return ctx;
            });
            auto wrapped = RenderWorkerPool::Wrap(*holder->pool, generation, holder->contexts);
            if (const auto *err = std::get_if<FrameError>(&wrapped)) {
                return *err;
            }
            holder->view.emplace(std::get<RenderWorkerPool>(wrapped));
            return holder;
        }

        const RenderWorkerPool &View() const noexcept
        {
            return *view;
        }

        sky::ThreadPool &Get() const noexcept
        {
            return *pool;
        }

    private:
        TestRenderWorkerPool() = default;

        std::vector<RenderWorkerContext *> contexts;
        std::unique_ptr<sky::ThreadPool>   pool;
        std::optional<RenderWorkerPool>    view;
    };
    inline std::unique_ptr<TestRenderWorkerPool> CreateTestWorkerPool(uint32_t workerCount, uint64_t generation = 1)
    {
        auto created = TestRenderWorkerPool::Create(workerCount, generation);
        if (const auto *err = std::get_if<FrameError>(&created)) {
            ADD_FAILURE() << "TestRenderWorkerPool::Create failed: " << err->message;
            return {};
        }
        return std::move(std::get<std::unique_ptr<TestRenderWorkerPool>>(created));
    }
    inline const RenderWorkerPool *WorkerPoolView(const std::unique_ptr<TestRenderWorkerPool> &pool) noexcept
    {
        return pool ? &pool->View() : nullptr;
    }
    inline std::variant<FrameError, SyncPoint> SubmitTestBufferUpload(IRenderBackend            &backend,
                                                                      BufferHandle               dst,
                                                                      uint64_t                   dstOffset,
                                                                      std::span<const uint8_t>   data,
                                                                      QueueClass                 preferredQueue = QueueClass::TRANSFER,
                                                                      uint64_t                   alignment      = 256u)
    {
        auto stagingRes = backend.AcquireUploadStaging(data.size(), alignment);
        if (const auto *err = std::get_if<FrameError>(&stagingRes)) {
            return *err;
        }
        const auto staging = std::get<UploadStaging>(stagingRes);
        if (!data.empty()) {
            std::memcpy(staging.cpuPtr, data.data(), data.size());
        }
        UploadCommand cmd{};
        cmd.kind          = UploadCommandKind::BUFFER;
        cmd.stagingToken  = staging.token;
        cmd.stagingOffset = 0u;
        cmd.byteSize      = data.size();
        cmd.dstBuffer     = dst;
        cmd.dstOffset     = dstOffset;
        auto submitRes    = backend.SubmitUploads(std::span<const UploadCommand>(&cmd, 1u), preferredQueue);
        if (std::holds_alternative<FrameError>(submitRes)) {
            (void)backend.ReleaseUploadStaging(staging.token);
        }
        return submitRes;
    }
    struct TestImageUploadDesc {
        ImageHandle              dst;
        uint32_t                 mipLevel         = 0u;
        uint32_t                 arrayLayer       = 0u;
        Offset3D                 imageOffset{};
        Extent3D                 imageExtent{};
        uint32_t                 rowPitch         = 0u;
        bool                     preserveContents = false;
        std::span<const uint8_t> data;
    };
    inline std::variant<FrameError, SyncPoint> SubmitTestImageUpload(IRenderBackend            &backend,
                                                                     const TestImageUploadDesc &desc,
                                                                     QueueClass                 preferredQueue = QueueClass::TRANSFER,
                                                                     uint64_t                   alignment      = 256u)
    {
        auto stagingRes = backend.AcquireUploadStaging(desc.data.size(), alignment);
        if (const auto *err = std::get_if<FrameError>(&stagingRes)) {
            return *err;
        }
        const auto staging = std::get<UploadStaging>(stagingRes);
        if (!desc.data.empty()) {
            std::memcpy(staging.cpuPtr, desc.data.data(), desc.data.size());
        }
        UploadCommand cmd{};
        cmd.kind             = UploadCommandKind::IMAGE;
        cmd.stagingToken     = staging.token;
        cmd.stagingOffset    = 0u;
        cmd.byteSize         = desc.data.size();
        cmd.dstImage         = desc.dst;
        cmd.mipLevel         = desc.mipLevel;
        cmd.arrayLayer       = desc.arrayLayer;
        cmd.imageOffset      = desc.imageOffset;
        cmd.imageExtent      = desc.imageExtent;
        cmd.rowPitch         = desc.rowPitch;
        cmd.preserveContents = desc.preserveContents;
        auto submitRes       = backend.SubmitUploads(std::span<const UploadCommand>(&cmd, 1u), preferredQueue);
        if (std::holds_alternative<FrameError>(submitRes)) {
            (void)backend.ReleaseUploadStaging(staging.token);
        }
        return submitRes;
    }
    inline std::variant<FrameError, FrameCompletion>
    ExecuteTestGraphFrame(IFrameContext                         &ctx,
                          std::shared_ptr<const FrozenFrameGraph> graph,
                          std::span<const SurfacePresentItem>     presents   = {},
                          std::span<const ReadbackRequest>        readbacks  = {},
                          const RenderWorkerPool                 *workerPool = nullptr)
    {
        auto slotRes = ctx.BeginSlot();
        if (const auto *err = std::get_if<FrameError>(&slotRes)) {
            return *err;
        }
        if (std::holds_alternative<FrameBusy>(slotRes)) {
            return FrameError{FrameErrorCode::INVALID_STATE, "BeginSlot returned FrameBusy"};
        }
        const auto slot       = std::get<BackendFrameSlot>(slotRes);
        auto       compileRes = ctx.Compile(slot, std::move(graph));
        if (const auto *err = std::get_if<FrameError>(&compileRes)) {
            (void)ctx.Discard(slot);
            return *err;
        }
        if (std::holds_alternative<FrameNoWork>(compileRes)) {
            (void)ctx.Discard(slot);
            FrameCompletion empty{};
            empty.status = FrameCompletionStatus::COMPLETE;
            return empty;
        }
        auto compiled    = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compileRes));
        auto dispatchRes = ctx.Dispatch(compiled, workerPool);
        if (const auto *err = std::get_if<FrameError>(&dispatchRes)) {
            (void)ctx.Discard(slot);
            return *err;
        }
        const auto                     ticket = std::get<EncodingTicket>(dispatchRes);
        std::unique_ptr<RecordedFrame> recorded;
        const auto                     start = std::chrono::steady_clock::now();
        while (!recorded) {
            auto collectRes = ctx.TryCollect(ticket);
            if (std::holds_alternative<FramePending>(collectRes)) {
                sky::aurora::gputest::PollWait(start);
                continue;
            }
            if (const auto *err = std::get_if<FrameError>(&collectRes)) {
                (void)ctx.Discard(slot);
                return *err;
            }
            if (const auto *failed = std::get_if<EncodingFailed>(&collectRes)) {
                (void)ctx.Discard(slot);
                return failed->error;
            }
            if (std::holds_alternative<EncodingCancelled>(collectRes)) {
                (void)ctx.Discard(slot);
                return FrameError{FrameErrorCode::ENCODE_FAILED, "Frame encoding cancelled"};
            }
            recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collectRes));
        }
        auto submitRes = ctx.Submit(recorded, presents, readbacks);
        if (const auto *rej = std::get_if<SubmissionRejected>(&submitRes)) {
            (void)ctx.Discard(slot);
            return rej->error;
        }
        const auto expectedSerial = std::get<SubmissionAccepted>(submitRes).token.serial;
        ctx.WaitIdle();
        std::array<FrameCompletion, 8> polled{};
        const size_t                   count = ctx.PollCompleted(polled);
        for (size_t i = 0; i < count; ++i) {
            if (polled[i].token.serial == expectedSerial) {
                return polled[i];
            }
        }
        return FrameError{FrameErrorCode::INVALID_STATE, "Completed submission missing after WaitIdle"};
    }
    inline uint64_t QueryCompletedSerial(const IRenderBackend &backend, const IFrameContext *frameContext = nullptr) noexcept
    {
        uint64_t   completed = frameContext ? frameContext->CompletedValue() : 0u;
        const auto retireSet = backend.CaptureRetireSet();
        for (const auto &point : retireSet.points) {
            if (backend.IsPointCompleted(point) && point.value > completed) {
                completed = point.value;
            }
        }
        return completed;
    }
    BufferHandle CreateBackendBuffer(IRenderBackend  &backend,
                                     uint64_t         size,
                                     BufferUsageFlags usage,
                                     MemoryType       memory = MemoryType::GPU_ONLY)
    {
        BackendBufferDesc desc{};
        desc.size   = size;
        desc.usage  = usage;
        desc.memory = memory;
        auto result = backend.CreateBuffer(desc);
        if (const auto *err = std::get_if<FrameError>(&result)) {
            ADD_FAILURE() << "CreateBuffer failed: " << err->message;
            return {};
        }
        return std::get<BufferHandle>(result);
    }
    ImageHandle CreateBackendImage(IRenderBackend &backend, const Image::Descriptor &desc, MemoryType memory = MemoryType::GPU_ONLY)
    {
        BackendImageDesc bdesc{};
        bdesc.imageType   = desc.imageType;
        bdesc.format      = desc.format;
        bdesc.extent      = desc.extent;
        bdesc.mipLevels   = desc.mipLevels;
        bdesc.arrayLayers = desc.arrayLayers;
        bdesc.samples     = desc.samples;
        bdesc.usage       = desc.usage;
        bdesc.viewUsage   = desc.viewUsage;
        bdesc.memory      = memory;
        auto result       = backend.CreateImage(bdesc);
        if (const auto *err = std::get_if<FrameError>(&result)) {
            ADD_FAILURE() << "CreateImage failed: " << err->message;
            return {};
        }
        return std::get<ImageHandle>(result);
    }
    SamplerHandle CreateBackendSampler(IRenderBackend &backend, const BackendSamplerDesc &desc = {})
    {
        auto result = backend.CreateSampler(desc);
        if (const auto *err = std::get_if<FrameError>(&result)) {
            ADD_FAILURE() << "CreateSampler failed: " << err->message;
            return {};
        }
        return std::get<SamplerHandle>(result);
    }
    inline std::variant<FrameError, GraphBufferHandle> ImportBackendBuffer(FrameGraphBuilder    &builder,
                                                                           const IRenderBackend &backend,
                                                                           BufferHandle          handle,
                                                                           CopyBufferState       initial,
                                                                           CopyBufferState       final,
                                                                           bool                  initialized)
    {
        const auto desc = backend.GetBufferDesc(handle);
        if (!desc)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Unknown backend buffer handle"};
        return builder.Import(handle, desc->size, desc->usage, initial, final, initialized);
    }
    inline FrameOperationResult RegisterGraphShader(FrameGraphBuilder &builder, const IRenderBackend &backend, ShaderHandle shader)
    {
        const auto refl = backend.GetShaderReflection(shader);
        if (!refl)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing shader reflection"};
        return builder.RegisterShaderMetadata(shader, refl);
    }
    inline FrameOperationResult RegisterGraphSampler(FrameGraphBuilder &builder, const IRenderBackend &backend, SamplerHandle sampler)
    {
        const auto desc = backend.GetSamplerDesc(sampler);
        if (!desc)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing sampler descriptor"};
        return builder.RegisterSamplerMetadata(sampler, *desc);
    }
    inline std::variant<FrameError, BackendUploadSlice>
    WriteUploadSlice(IFrameContext &frameContext, BackendFrameSlot slot, std::span<const std::byte> data, uint64_t alignment = 256)
    {
        auto slice = frameContext.AllocateFrameUpload(slot, data.size(), alignment);
        if (auto *ok = std::get_if<BackendUploadSlice>(&slice)) {
            if (!data.empty() && ok->cpuPtr)
                std::memcpy(ok->cpuPtr, data.data(), data.size());
        }
        return slice;
    }
    inline ReadbackRequest MakeBufferReadback(BufferHandle buffer, uint64_t size, uint64_t offset = 0, uint64_t requestId = 1) noexcept
    {
        ReadbackRequest req{};
        req.requestId = requestId;
        req.kind      = ReadbackKind::BUFFER;
        req.buffer    = buffer;
        req.offset    = offset;
        req.size      = size;
        return req;
    }
    inline std::vector<uint8_t> TakeReadbackBytes(IFrameContext &frameContext, uint64_t requestId = 1)
    {
        auto completed = frameContext.ConsumeReadbacks();
        for (auto &item : completed) {
            if (item.requestId == requestId) {
                EXPECT_TRUE(item.succeeded) << item.error.message;
                return std::move(item.payload);
            }
        }
        ADD_FAILURE() << "Missing completed readback requestId=" << requestId;
        return {};
    }
    std::vector<ShaderBindingPolicy> ComputeUniformPolicies(bool dynamic)
    {
        return dynamic ? std::vector<ShaderBindingPolicy>{{0, 1}, {0, 3}} : std::vector<ShaderBindingPolicy>{};
    }
    std::pair<std::shared_ptr<const FrozenFrameGraph>, BufferHandle>
    ComputeUniformGraph(IRenderBackend &backend, ShaderHandle shader, bool dynamic)
    {
        auto upload   = CreateBackendBuffer(backend, 1024, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU);
        auto uniform  = CreateBackendBuffer(backend, 1024, BufferUsageFlagBit::UNIFORM | BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_ONLY);
        auto storage  = CreateBackendBuffer(backend, 64, BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY);
        auto readback = CreateBackendBuffer(backend, 64, BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_TO_CPU);
        if (!upload.IsValid() || !uniform.IsValid() || !storage.IsValid() || !readback.IsValid()) {
            ADD_FAILURE() << "Compute uniform buffer allocation failed";
            return {};
        }
        std::array<uint32_t, 256> values{};
        values[64]  = 11;
        values[128] = 7;
        if (std::holds_alternative<FrameError>(backend.WriteHostBuffer(upload, 0, std::as_bytes(std::span{values})))) {
            ADD_FAILURE() << "Compute uniform upload write failed";
            return {};
        }
        FrameGraphBuilder builder;
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, backend, shader)));
        const auto source =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, backend, upload, CopyBufferState::HOST_WRITE, CopyBufferState::HOST_WRITE, true));
        const auto constants =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, backend, uniform, CopyBufferState::COMMON, CopyBufferState::SHADER_READ, false));
        const auto output =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, backend, storage, CopyBufferState::COMMON, CopyBufferState::UNORDERED_ACCESS, false));
        const auto host =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, backend, readback, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({source, constants, 0, 0, 1024})));
        FrameComputePass    pass;
        ComputeBindingDraft passBindings;
        pass.shader   = shader;
        pass.dispatch = CmdDispatch{4, 1, 1};
        for (const auto binding : {3u, 1u}) {
            const uint32_t offset = binding == 3 ? 512 : 256;
            passBindings.buffers.push_back({0, binding, {constants, dynamic ? 0u : offset, 16}, dynamic ? offset : 0, FrameAccessMode::READ});
        }
        passBindings.buffers.push_back({1, 0, {output, 0, 16}, 0, FrameAccessMode::WRITE});
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(pass, std::move(passBindings))));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Compute(std::move(pass))));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({output, host, 0, 0, 16})));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({host, 0, 16})));
        return {std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze()), readback};
    }
    std::pair<std::shared_ptr<const FrozenFrameGraph>, BufferHandle>
    RepeatedComputeUniformGraph(IRenderBackend &backend, ShaderHandle shader, bool dynamic, bool changeStaticRange = false)
    {
        auto [graph, readback] = ComputeUniformGraph(backend, shader, dynamic);
        if (!graph)
            return {};
        auto  data        = graph->GetData();
        auto &first       = std::get<FrameComputePass>(data.passes[1]);
        first.sideEffect  = true;
        auto second       = first;
        second.sideEffect = false;
        for (auto &use : second.groups)
            if (use.group)
                use.group = std::make_shared<const FrameBindingGroup>(use.group->GetData());
        if (dynamic) {
            second.groups[0].bufferUses = {{1, 512}, {3, 256}};
        } else if (changeStaticRange) {
            auto group = second.groups[0].group->GetData();
            for (auto &binding : group.buffers)
                binding.range.offset = binding.binding == 1 ? 512 : 256;
            second.groups[0].group = std::make_shared<const FrameBindingGroup>(std::move(group));
        }
        data.passes.insert(data.passes.begin() + 2, std::move(second));
        return {std::make_shared<const FrozenFrameGraph>(graph->GetId(), std::move(data)), readback};
    }
    std::pair<std::shared_ptr<const FrozenFrameGraph>, BufferHandle> RasterStorageGraph(IRenderBackend &backend, bool computeProducer)
    {
        const auto shader   = CompileGpuGraphicsShader(backend, kGpuRasterStorageSource, "VSMain", "PSMain");
        const auto storage  = CreateBackendBuffer(backend, 64, BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::VERTEX | BufferUsageFlagBit::TRANSFER_DST);
        const auto upload   = CreateBackendBuffer(backend, 64, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU);
        auto       readback = CreateBackendBuffer(backend, 256, BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_TO_CPU);
        FrameGraphImage target;
        target.descriptor.format = PixelFormat::RGBA8_UNORM;
        target.descriptor.extent = {8, 8, 1};
        target.descriptor.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
        target.image             = CreateBackendImage(backend, target.descriptor);
        if (!shader.IsValid() || !storage.IsValid() || !upload.IsValid() || !readback.IsValid() || !target.image.IsValid())
            return {};
        std::array<uint32_t, 16> values;
        for (uint32_t i = 0; i < values.size(); ++i)
            values[i] = i + 7;
        if (std::holds_alternative<FrameError>(backend.WriteHostBuffer(upload, 0, std::as_bytes(std::span{values}))))
            return {};
        FrameGraphBuilder builder;
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, backend, shader)));
        const auto buffer =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, backend, storage, CopyBufferState::COMMON, CopyBufferState::COMMON, false));
        if (computeProducer) {
            const auto computeShader = CompileGpuComputeShader(backend, kGpuComputeSource, "CSMain");
            if (!computeShader.IsValid())
                return {};
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, backend, computeShader)));
            FrameComputePass    compute;
            ComputeBindingDraft computeBindings;
            compute.shader   = computeShader;
            compute.dispatch = CmdDispatch{16, 1, 1};
            computeBindings.buffers.push_back({0, 0, {buffer, 0, 64}, 0, FrameAccessMode::WRITE});
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(compute, std::move(computeBindings))));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Compute(std::move(compute))));
        } else {
            const auto source =
                std::get<GraphBufferHandle>(ImportBackendBuffer(builder, backend, upload, CopyBufferState::HOST_WRITE, CopyBufferState::HOST_WRITE, true));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({source, buffer, 0, 0, 64})));
        }
        const auto         color = std::get<GraphImageHandle>(builder.Import(std::move(target)));
        RasterDraw         draw;
        RasterBindingDraft drawBindings;
        draw.shader  = shader;
        draw.command = {3, 1, 0, 0};
        draw.vertices.push_back({{buffer, 0, 64}, 4});
        draw.attributes.push_back({0, 0, 0, Format::U_RGBA8, "COLOR", 0});
        drawBindings.storage.push_back({0, 0, {buffer, 0, 64}, 0});
        FrameRasterPass raster;
        raster.color   = color;
        const auto ref = backend.GetShaderReflection(shader);
        EXPECT_TRUE(ref);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, *ref, std::move(drawBindings))));
        raster.draws.push_back(std::move(draw));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(raster))));
        const auto host =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, backend, readback, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
        BufferImageCopy region;
        region.imageExtent = {8, 8, 1};
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({host, color, region, ImageCopyDirection::IMAGE_TO_BUFFER})));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({host, 0, 256})));
        return {std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze()), readback};
    }
    std::weak_ptr<const void> TrackGraphGpuPayload(std::shared_ptr<const FrozenFrameGraph> &graph)
    {
        auto data                      = graph->GetData();
        data.payload                   = std::make_shared<std::shared_ptr<const void>>(data.payload);
        std::weak_ptr<const void> weak = data.payload;
        graph                          = std::make_shared<const FrozenFrameGraph>(graph->GetId(), std::move(data));
        return weak;
    }
    struct Finally {
        std::function<void()> fn;
        ~Finally()
        {
            fn();
        }
    };
    FenceQueryResult Await(Fence &fence)
    {
        const auto start    = std::chrono::steady_clock::now();
        const auto deadline = start + 5s;
        auto       result   = fence.Query();
        while (result.status == FenceStatus::PENDING && std::chrono::steady_clock::now() < deadline) {
            sky::aurora::gputest::PollWait(start);
            result = fence.Query();
        }
        return result;
    }
    std::shared_ptr<const PrepareProducts> PreparePayload(uint32_t seed)
    {
        constexpr SceneId scene{0, 1};
        CpuSceneStore     store;
        FramePacket       packet;
        packet.sequence = 1;
        packet.commands.emplace_back(CreateScene{scene, {}});
        for (uint32_t i = 0; i < 2; ++i) {
            CreateRenderEntity object;
            object.id          = {scene, {i, 1}};
            object.world.v[12] = static_cast<float>(seed + i * 7);
            packet.commands.emplace_back(std::move(object));
        }
        if (!store.Apply(packet).Succeeded())
            return {};
        auto scheduler = ScenePrepareScheduler::Create({2});
        if (!scheduler.scheduler)
            return {};
        auto       frame = store.Freeze();
        SystemDesc system{1, "GpuProbePayload"};
        system.accesses = {ComponentAccess<RenderTransform>("scene", SceneAccessOwner(scene), AccessMode::READ)};
        auto submitted =
            scheduler.scheduler->Submit(*frame, {system},
                                        [scene](const FrozenPrepareContext &context) {
                                            context.Read<RenderTransform>(scene).ForEach([&](RenderEntityId, const RenderTransform &transform) {
                                                std::array<uint32_t, 16> values;
                                                for (uint32_t i = 0; i < values.size(); ++i)
                                                    values[i] = static_cast<uint32_t>(transform.world.v[12]) * 31 + i;
                                                EXPECT_TRUE(context.Emit(1, std::as_bytes(std::span{values})));
                                            });
                                        },
                                        {{1, scene, 1}}, {{1, 1, 64, 0}});
        if (!submitted.Accepted())
            return {};
        const auto &result = submitted.group->Wait();
        return result.Succeeded() ? result.products : nullptr;
    }
    void HostReadBarrier(Device *device, CommandBuffer *command)
    {
        if (device->GetAPI() != API::VULKAN)
            return;
        // Probe-only native host visibility; the future graph compiler must emit this dependency itself.
        VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        barrier.srcStageMask  = VK_PIPELINE_STAGE_2_COPY_BIT;
        barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        barrier.dstStageMask  = VK_PIPELINE_STAGE_2_HOST_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        VkDependencyInfo info{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        info.memoryBarrierCount = 1;
        info.pMemoryBarriers    = &barrier;
        static_cast<VulkanDevice *>(device)->GetDeviceFn().vkCmdPipelineBarrier2(static_cast<VulkanCommandBuffer *>(command)->GetNativeHandle(),
                                                                                 &info);
    }
    struct RasterDynamicUniform {
        uint32_t set = 0, binding = 0;
        bool     operator==(const RasterDynamicUniform &) const = default;
    };
    struct RasterShaderRequest {
        ShaderResolver::Request           vertex, fragment;
        std::vector<RasterDynamicUniform> dynamicUniforms;
    };
    inline std::variant<FrameError, ShaderHandle>
    ResolveRasterShader(IRenderBackend &backend, ShaderResolver &resolver, const RasterShaderRequest &request)
    {
        const auto api = backend.GetAPI();
        if (api != API::VULKAN && api != API::DX12 && api != API::METAL)
            return FrameError{FrameErrorCode::UNSUPPORTED};
        const auto target = static_cast<uint32_t>(api == API::VULKAN ? ShaderTarget::SPIRV : api == API::METAL ? ShaderTarget::MSL : ShaderTarget::DXIL);
        if (request.vertex.stage != ShaderStageFlagBit::VS || request.fragment.stage != ShaderStageFlagBit::FS || request.vertex.target != target ||
            request.fragment.target != target || request.vertex.entry.empty() || request.fragment.entry.empty() ||
            request.dynamicUniforms.size() > 32)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid raster shader stages/target"};
        ShaderCompileResult vertex, fragment;
        std::string         message;
        if (!resolver.ResolveShader(request.vertex, vertex, &message) || !resolver.ResolveShader(request.fragment, fragment, &message))
            return FrameError{FrameErrorCode::COMPILE_FAILED, std::move(message)};
        ShaderReflection reflection;
        reflection.vertexInputs = vertex.reflection.vertexInputs;
        for (const auto *result : {&vertex, &fragment}) {
            for (const auto &pc : result->reflection.pushConstants) {
                if (!pc.size || (pc.offset % 4u) != 0u || (pc.size % 4u) != 0u || pc.offset > MAX_PUSH_CONSTANT_BYTES ||
                    pc.size > MAX_PUSH_CONSTANT_BYTES - pc.offset)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Raster push constant range exceeds 128 bytes or 4-byte alignment"};
            }
            for (const auto &resource : result->reflection.resources)
                if (!IsRasterResourceSupported(resource))
                    return FrameError{FrameErrorCode::UNSUPPORTED, "Unsupported raster resource"};
            if (!MergeShaderReflections(result->reflection, reflection, message))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, std::move(message)};
        }
        for (const auto &binding : request.dynamicUniforms) {
            auto found = std::find_if(reflection.resources.begin(), reflection.resources.end(),
                                      [&](const auto &r) { return r.set == binding.set && r.binding == binding.binding; });
            if (found == reflection.resources.end() || found->type != ShaderResourceType::UNIFORM_BUFFER)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing or duplicate dynamic UBO binding"};
            found->type = ShaderResourceType::UNIFORM_BUFFER_DYNAMIC;
        }
        std::string reflectionError;
        if (!ValidateShaderReflection(reflection, reflectionError))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid raster reflection: " + reflectionError};
        ShaderParameterTable parameterTable;
        if (!BuildShaderParameterTable(reflection, 1, {}, parameterTable, reflectionError))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid raster parameter table: " + reflectionError};
        ShaderSpecialization specialization;
        if (!BuildShaderSpecialization(request.vertex.variant, vertex, specialization, message) ||
            !BuildShaderSpecialization(request.fragment.variant, fragment, specialization, message))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, std::move(message)};
        BackendShaderDesc descriptor{};
        descriptor.stages = {std::make_shared<const ShaderStageArtifact>(vertex), std::make_shared<const ShaderStageArtifact>(fragment)};
        descriptor.reflection     = std::move(reflection);
        descriptor.specialization = std::move(specialization);
        for (const auto &binding : request.dynamicUniforms)
            descriptor.bindingPolicies.push_back({binding.set, binding.binding, ShaderResourceType::UNIFORM_BUFFER_DYNAMIC});
        return backend.CreateShader(descriptor);
    }
} // namespace
