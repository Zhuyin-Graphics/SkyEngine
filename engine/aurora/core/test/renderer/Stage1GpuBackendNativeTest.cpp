#include <aurora/backend/BackendTypes.h>
#include <aurora/backend/BindlessTypes.h>
#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/backend/RenderWorkerContext.h>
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
#include <core/async/ThreadPool.h>
#include <core/platform/Platform.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

using namespace sky;
using namespace sky::aurora;
using namespace std::chrono_literals;

namespace {

    enum class NativeBackendMode : uint8_t {
        VULKAN_DYNAMIC_RENDERING = 0,
        VULKAN_RENDERPASS2,
#if defined(SKY_PLATFORM_WINDOWS)
        DX12,
#endif
#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)
        METAL,
#endif
    };

    const char *ModeName(NativeBackendMode mode) noexcept
    {
        switch (mode) {
        case NativeBackendMode::VULKAN_DYNAMIC_RENDERING: return "VulkanDynamicRendering";
        case NativeBackendMode::VULKAN_RENDERPASS2: return "VulkanRenderPass2";
#if defined(SKY_PLATFORM_WINDOWS)
        case NativeBackendMode::DX12: return "DX12";
#endif
#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)
        case NativeBackendMode::METAL: return "Metal";
#endif
        }
        return "Unknown";
    }

    class ScopedRenderWorkerPool final {
    public:
        static std::variant<FrameError, std::unique_ptr<ScopedRenderWorkerPool>> Create(uint32_t workerCount, uint64_t generation = 1u)
        {
            if (workerCount == 0u || generation == 0u) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "ScopedRenderWorkerPool requires nonzero workerCount and generation"};
            }
            auto holder = std::unique_ptr<ScopedRenderWorkerPool>(new ScopedRenderWorkerPool());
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

    private:
        ScopedRenderWorkerPool() = default;

        std::vector<RenderWorkerContext *> contexts;
        std::unique_ptr<sky::ThreadPool>   pool;
        std::optional<RenderWorkerPool>    view;
    };

    template <class Fn>
    bool InvokeToggle(Fn &&fn)
    {
        using R = std::invoke_result_t<Fn>;
        if constexpr (std::is_void_v<R>) {
            fn();
            return true;
        } else if constexpr (std::is_same_v<R, bool>) {
            return fn();
        } else {
            return std::holds_alternative<FrameOperationComplete>(fn());
        }
    }

    constexpr const char *kShaderPrologue = R"(
[__AttributeUsage(_AttributeTargets.Var)]
struct AuroraResourceAttribute { int logicalSet; int logicalBinding; string owner; };
[__AttributeUsage(_AttributeTargets.Var)]
struct AuroraFieldAttribute { string path; };
#if AURORA_TARGET_DXIL
#define STAGE1_REG(reg, sp) : register(reg, sp)
#else
#define STAGE1_REG(reg, sp)
#endif
)";

    constexpr const char *kComputeAddSource = R"(
[AuroraResource(0,0,"stage1/compute-add")] [[vk::binding(0,0)]] StructuredBuffer<uint> gUploaded STAGE1_REG(t0, space0);
[AuroraResource(0,1,"stage1/compute-add")] [[vk::binding(1,0)]] StructuredBuffer<uint> gCopied STAGE1_REG(t1, space0);
[AuroraResource(0,2,"stage1/compute-add")] [[vk::binding(2,0)]] RWStructuredBuffer<uint> gOut STAGE1_REG(u2, space0);
[numthreads(1,1,1)]
void CSMain(uint3 id : SV_DispatchThreadID) {
    gOut[id.x] = gUploaded[id.x] + gCopied[id.x];
}
)";

    constexpr const char *kComputeOffsetSource = R"(
[AuroraResource(0,0,"stage1/compute-offset")] [[vk::binding(0,0)]] StructuredBuffer<uint> gIn STAGE1_REG(t0, space0);
[AuroraResource(0,1,"stage1/compute-offset")] [[vk::binding(1,0)]] RWStructuredBuffer<uint> gOut STAGE1_REG(u1, space0);
[numthreads(1,1,1)]
void CSMain(uint3 id : SV_DispatchThreadID) {
    gOut[id.x] = gIn[id.x] + 7u;
}
)";

    constexpr const char *kSampleTexSource = R"(
[AuroraResource(0,0,"stage1/sample-tex")] [[vk::binding(0,0)]] Texture2D<float4> gTex STAGE1_REG(t0, space0);
[AuroraResource(0,1,"stage1/sample-tex")] [[vk::binding(1,0)]] SamplerState gSmp STAGE1_REG(s1, space0);
float4 VSMain(uint i : SV_VertexID) : SV_Position {
    float2 positions[3] = {float2(-1.0, -1.0), float2(-1.0, 3.0), float2(3.0, -1.0)};
    return float4(positions[i], 0.0, 1.0);
}
float4 PSMain(float4 pos : SV_Position) : SV_Target {
    return gTex.Sample(gSmp, float2(0.5, 0.5));
}
)";

    constexpr const char *kSolidQuadSource = R"(
float4 VSMain(uint i : SV_VertexID) : SV_Position {
    float2 positions[3] = {float2(-1.0, -1.0), float2(-1.0, 3.0), float2(3.0, -1.0)};
    return float4(positions[i], 0.0, 1.0);
}
float4 PSMain() : SV_Target {
    return float4(0.25, 0.5, 0.75, 1.0);
}
)";

    constexpr const char *kSamplerDedupSource = R"(
struct DrawParams {
    [AuroraField("tint")] float4 tint;
};
[AuroraResource(0,0,"stage1/dedup")] [[vk::binding(0,0)]] ConstantBuffer<DrawParams> gParams STAGE1_REG(b0, space0);
[AuroraResource(0,1,"stage1/dedup")] [[vk::binding(1,0)]] Texture2D<float4> gTex STAGE1_REG(t1, space0);
[AuroraResource(0,2,"stage1/dedup")] [[vk::binding(2,0)]] SamplerState gSmp0 STAGE1_REG(s2, space0);
[AuroraResource(0,3,"stage1/dedup")] [[vk::binding(3,0)]] SamplerState gSmp1 STAGE1_REG(s3, space0);
[AuroraResource(0,4,"stage1/dedup")] [[vk::binding(4,0)]] SamplerState gSmp2 STAGE1_REG(s4, space0);
[AuroraResource(0,5,"stage1/dedup")] [[vk::binding(5,0)]] SamplerState gSmp3 STAGE1_REG(s5, space0);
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

    constexpr const char *kYUpParitySource = R"(
struct VSOut {
    float4 position : SV_Position;
    float4 color    : COLOR0;
};
[shader("vertex")]
VSOut VSMain(uint id : SV_VertexID) {
    VSOut o;
    if (id < 3u) {
        // CCW triangle in +Y up NDC strictly inside the upper half (top framebuffer rows).
        const float2 verts[3] = {float2(-0.9, 0.1), float2(0.9, 0.1), float2(0.0, 0.95)};
        o.position = float4(verts[id], 0.0, 1.0);
        o.color    = float4(0.0, 1.0, 0.0, 1.0);
    } else {
        // CW triangle in +Y up NDC strictly inside the lower half; must be back-face culled.
        const float2 verts[3] = {float2(-0.9, -0.95), float2(0.0, -0.1), float2(0.9, -0.95)};
        o.position = float4(verts[id - 3u], 0.0, 1.0);
        o.color    = float4(1.0, 0.0, 0.0, 1.0);
    }
    return o;
}
[shader("fragment")]
float4 FSMain(VSOut input) : SV_Target {
    return input.color;
}
)";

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

    struct LocalArtifactKey {
        ShaderTarget       target = ShaderTarget::SPIRV;
        ShaderStageFlagBit stage  = ShaderStageFlagBit::VS;
        std::string        entry;
        std::string        source;
        bool               operator==(const LocalArtifactKey &) const = default;
    };

    struct LocalArtifactKeyHash {
        size_t operator()(const LocalArtifactKey &k) const noexcept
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
        static std::mutex                                                                    cacheMutex;
        static std::unordered_map<LocalArtifactKey, ShaderStageArtifactPtr, LocalArtifactKeyHash> cache;

        const auto        target = TargetForApi(api);
        const std::string full   = std::string(kShaderPrologue) + source;
        LocalArtifactKey  key{target, stage, entry, full};
        {
            std::lock_guard lock(cacheMutex);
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

        auto artifact = std::make_shared<const ShaderStageArtifact>(std::move(result));
        std::lock_guard lock(cacheMutex);
        auto [it, inserted] = cache.emplace(std::move(key), artifact);
        return it->second;
    }

    ShaderHandle CreateComputeShader(IRenderBackend &backend, const std::string &source, const char *entry = "CSMain")
    {
        const auto cs = CompileStageCached(backend.GetAPI(), source, ShaderStageFlagBit::CS, entry);
        if (!cs) {
            return {};
        }
        ShaderReflection merged;
        std::string      error;
        if (!MergeShaderReflections(cs->reflection, merged, error)) {
            ADD_FAILURE() << "MergeShaderReflections(CS) failed: " << error;
            return {};
        }
        BackendShaderDesc desc;
        desc.stages.push_back(cs);
        desc.reflection = std::move(merged);
        desc.debugName  = entry;
        const auto res  = backend.CreateShader(desc);
        if (!std::holds_alternative<ShaderHandle>(res)) {
            ADD_FAILURE() << "CreateShader(CS) failed: " << std::get<FrameError>(res).message;
            return {};
        }
        return std::get<ShaderHandle>(res);
    }

    ShaderHandle CreateRasterShader(IRenderBackend &backend, const std::string &source, const char *vsEntry = "VSMain", const char *psEntry = "PSMain")
    {
        const auto vs = CompileStageCached(backend.GetAPI(), source, ShaderStageFlagBit::VS, vsEntry);
        const auto ps = CompileStageCached(backend.GetAPI(), source, ShaderStageFlagBit::FS, psEntry);
        if (!vs || !ps) {
            return {};
        }
        ShaderReflection merged;
        merged.vertexInputs = vs->reflection.vertexInputs;
        std::string error;
        if (!MergeShaderReflections(vs->reflection, merged, error) || !MergeShaderReflections(ps->reflection, merged, error)) {
            ADD_FAILURE() << "MergeShaderReflections(VS/FS) failed: " << error;
            return {};
        }
        BackendShaderDesc desc;
        desc.stages.push_back(vs);
        desc.stages.push_back(ps);
        desc.reflection = std::move(merged);
        desc.debugName  = psEntry;
        const auto res  = backend.CreateShader(desc);
        if (!std::holds_alternative<ShaderHandle>(res)) {
            ADD_FAILURE() << "CreateShader(Raster) failed: " << std::get<FrameError>(res).message;
            return {};
        }
        return std::get<ShaderHandle>(res);
    }

    class Stage1GpuBackendNativeTest : public ::testing::TestWithParam<NativeBackendMode> {
    protected:
        void SetUp() override
        {
            const auto mode = GetParam();

            Instance::Descriptor desc{};
            desc.appName          = "Stage1GpuBackendNativeTest";
            desc.engineName       = "SkyEngine";
            desc.enableDebugLayer = true;
            switch (mode) {
            case NativeBackendMode::VULKAN_DYNAMIC_RENDERING:
                desc.api                     = API::VULKAN;
                desc.vulkan.dynamicRendering = true;
                break;
            case NativeBackendMode::VULKAN_RENDERPASS2:
                desc.api                     = API::VULKAN;
                desc.vulkan.dynamicRendering = false;
                break;
#if defined(SKY_PLATFORM_WINDOWS)
            case NativeBackendMode::DX12:
                desc.api = API::DX12;
                break;
#endif
#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)
            case NativeBackendMode::METAL:
                desc.api = API::METAL;
                break;
#endif
            }

            auto acquired = Instance::Get()->Acquire(desc);
            if (std::holds_alternative<GpuError>(acquired)) {
                const auto &err = std::get<GpuError>(acquired);
                if (err.code == GpuErrorCode::UNSUPPORTED) {
                    GTEST_SKIP() << ModeName(mode) << " unsupported on this host (code=" << static_cast<uint32_t>(err.code) << ")";
                }
                FAIL() << "Instance::Acquire failed for " << ModeName(mode) << " (code=" << static_cast<uint32_t>(err.code) << ")";
            }
            session = std::move(std::get<std::unique_ptr<Instance::DeviceSession>>(acquired));
            ASSERT_NE(session, nullptr);
            ASSERT_NE(session->GetDevice(), nullptr);

            RenderBackendInit init{};
            init.inflightFrames        = 2u;
            init.resourceDescriptors   = 4096u;
            init.samplerDescriptors    = desc.api == API::DX12 ? 512u : 2048u;
            init.descriptorSets        = 1024u;
            init.renderTargets         = 256u;
            init.transientAliasingMode = TransientAliasingMode::HEAP;

            auto bkRes = session->GetDevice()->CreateRenderBackend(init);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(bkRes))
                << (std::holds_alternative<FrameError>(bkRes) ? std::get<FrameError>(bkRes).message : "unknown");
            backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(bkRes));
            ASSERT_NE(backend, nullptr);

            FrameContextInit fcInit{};
            fcInit.inflightFrames               = init.inflightFrames;
            fcInit.transientResourceDescriptors = init.resourceDescriptors;
            fcInit.transientSamplerDescriptors  = init.samplerDescriptors;
            fcInit.descriptorSets               = init.descriptorSets;
            fcInit.renderTargets                = init.renderTargets;
            auto ctxRes = backend->CreateFrameContext(fcInit);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxRes))
                << (std::holds_alternative<FrameError>(ctxRes) ? std::get<FrameError>(ctxRes).message : "unknown");
            frameContext = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxRes));
            ASSERT_NE(frameContext, nullptr);
        }

        void TearDown() override
        {
            if (frameContext) {
                frameContext->SetCompletionNotify(nullptr);
                frameContext->WaitIdle();
                frameContext.reset();
            }
            if (backend) {
                backend->WaitIdle();
                for (const auto bl : ownedBindless) {
                    (void)backend->UnregisterBindless(bl);
                }
                for (const auto sh : ownedShaders) {
                    (void)backend->DestroyShader(sh);
                }
                for (const auto sm : ownedSamplers) {
                    (void)backend->DestroySampler(sm);
                }
                for (const auto im : ownedImages) {
                    (void)backend->DestroyImage(im);
                }
                for (const auto bf : ownedBuffers) {
                    (void)backend->DestroyBuffer(bf);
                }
                ownedBindless.clear();
                ownedShaders.clear();
                ownedSamplers.clear();
                ownedImages.clear();
                ownedBuffers.clear();
                backend->WaitIdle();
                backend.reset();
            }
            session.reset();
        }

        BufferHandle OwnBuffer(const BackendBufferDesc &desc)
        {
            const auto res = backend->CreateBuffer(desc);
            if (!std::holds_alternative<BufferHandle>(res)) {
                ADD_FAILURE() << "CreateBuffer failed: " << std::get<FrameError>(res).message;
                return {};
            }
            const auto h = std::get<BufferHandle>(res);
            ownedBuffers.push_back(h);
            return h;
        }

        ImageHandle OwnImage(const BackendImageDesc &desc)
        {
            const auto res = backend->CreateImage(desc);
            if (!std::holds_alternative<ImageHandle>(res)) {
                ADD_FAILURE() << "CreateImage failed: " << std::get<FrameError>(res).message;
                return {};
            }
            const auto h = std::get<ImageHandle>(res);
            ownedImages.push_back(h);
            return h;
        }

        SamplerHandle OwnSampler(const BackendSamplerDesc &desc)
        {
            const auto res = backend->CreateSampler(desc);
            if (!std::holds_alternative<SamplerHandle>(res)) {
                ADD_FAILURE() << "CreateSampler failed: " << std::get<FrameError>(res).message;
                return {};
            }
            const auto h = std::get<SamplerHandle>(res);
            ownedSamplers.push_back(h);
            return h;
        }

        ShaderHandle OwnComputeShader(const std::string &source, const char *entry = "CSMain")
        {
            const auto h = CreateComputeShader(*backend, source, entry);
            if (h.IsValid()) {
                ownedShaders.push_back(h);
            }
            return h;
        }

        ShaderHandle OwnRasterShader(const std::string &source, const char *vsEntry = "VSMain", const char *psEntry = "PSMain")
        {
            const auto h = CreateRasterShader(*backend, source, vsEntry, psEntry);
            if (h.IsValid()) {
                ownedShaders.push_back(h);
            }
            return h;
        }

        FrameCollectResult CollectEncode(const EncodingTicket &ticket)
        {
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            auto       res      = frameContext->TryCollect(ticket);
            while (std::holds_alternative<FramePending>(res) && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::yield();
                res = frameContext->TryCollect(ticket);
            }
            return res;
        }

        FrameCompletion RunSingleFrame(const std::shared_ptr<const FrozenFrameGraph> &graph,
                                       std::span<const ReadbackRequest>               readbacks,
                                       const RenderWorkerPool                        *pool = nullptr)
        {
            const auto slotRes = frameContext->BeginSlot();
            EXPECT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
            if (!std::holds_alternative<BackendFrameSlot>(slotRes)) {
                return {};
            }
            const auto slot = std::get<BackendFrameSlot>(slotRes);

            auto compRes = frameContext->Compile(slot, graph);
            EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compRes))
                << (std::holds_alternative<FrameError>(compRes) ? std::get<FrameError>(compRes).message : "no-work");
            if (!std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compRes)) {
                (void)frameContext->Discard(slot);
                return {};
            }
            auto       compiled = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compRes));
            const auto dispRes  = frameContext->Dispatch(compiled, pool);
            EXPECT_TRUE(std::holds_alternative<EncodingTicket>(dispRes));
            if (!std::holds_alternative<EncodingTicket>(dispRes)) {
                (void)frameContext->Discard(slot);
                return {};
            }
            auto collRes = CollectEncode(std::get<EncodingTicket>(dispRes));
            EXPECT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collRes));
            if (!std::holds_alternative<std::unique_ptr<RecordedFrame>>(collRes)) {
                (void)frameContext->Discard(slot);
                return {};
            }
            auto       recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collRes));
            const auto subRes   = frameContext->Submit(recorded, {}, readbacks);
            EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(subRes));
            if (!std::holds_alternative<SubmissionAccepted>(subRes)) {
                (void)frameContext->Discard(slot);
                return {};
            }

            std::array<FrameCompletion, 1> completed{};
            const auto                     deadline = std::chrono::steady_clock::now() + 5s;
            while (std::chrono::steady_clock::now() < deadline) {
                if (frameContext->PollCompleted(completed) == 1u) {
                    return std::move(completed[0]);
                }
                std::this_thread::yield();
            }
            ADD_FAILURE() << "Timed out waiting for GPU frame completion";
            return {};
        }

        std::unique_ptr<Instance::DeviceSession> session;
        std::unique_ptr<IRenderBackend>          backend;
        std::unique_ptr<IFrameContext>           frameContext;
        std::vector<BufferHandle>                ownedBuffers;
        std::vector<ImageHandle>                 ownedImages;
        std::vector<SamplerHandle>               ownedSamplers;
        std::vector<ShaderHandle>                ownedShaders;
        std::vector<BindlessHandle>              ownedBindless;
    };

} // namespace

TEST_P(Stage1GpuBackendNativeTest, HostWriteZeroCopyUploadsCopyComputeRasterAndReadback)
{
    const auto csAdd  = OwnComputeShader(kComputeAddSource);
    const auto rsTex  = OwnRasterShader(kSampleTexSource);
    ASSERT_TRUE(csAdd.IsValid() && rsTex.IsValid());
    const auto csRefl = backend->GetShaderReflection(csAdd);
    const auto rsRefl = backend->GetShaderReflection(rsTex);
    ASSERT_TRUE(csRefl && rsRefl);

    const auto hostSrc = OwnBuffer({64u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU, "hostSrc"});
    const auto gpuUploaded =
        OwnBuffer({64u, BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_ONLY, "gpuUploaded"});
    const auto gpuComputeOut =
        OwnBuffer({64u, BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY, "gpuComputeOut"});
    const auto gpuPixelOut =
        OwnBuffer({256u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY, "gpuPixelOut"});

    BackendImageDesc texDesc{};
    texDesc.format    = PixelFormat::RGBA8_UNORM;
    texDesc.extent    = {8u, 8u, 1u};
    texDesc.usage     = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
    texDesc.debugName = "uploadedTex";
    const auto texImg = OwnImage(texDesc);

    BackendSamplerDesc smpDesc{};
    smpDesc.minFilter  = Filter::NEAREST;
    smpDesc.magFilter  = Filter::NEAREST;
    smpDesc.mipmapMode = MipFilter::NEAREST;
    const auto sampler = OwnSampler(smpDesc);

    // GPU_ONLY buffer rejects WriteHostBuffer; CPU_TO_GPU accepts WriteHostBuffer.
    const std::array<uint32_t, 4> hostVals{1u, 2u, 3u, 4u};
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend->WriteHostBuffer(gpuUploaded, 0u, std::as_bytes(std::span{hostVals}))));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->WriteHostBuffer(hostSrc, 0u, std::as_bytes(std::span{hostVals}))));

    // Async streaming upload batch (buffer + 2D image) without WaitIdle to prove cross-queue sync.
    const std::array<uint32_t, 4> uploadVals{10u, 20u, 30u, 40u};
    std::vector<uint8_t>          uploadBufBytes(sizeof(uploadVals));
    std::memcpy(uploadBufBytes.data(), uploadVals.data(), sizeof(uploadVals));

    std::vector<uint8_t> texPixels(8u * 8u * 4u, 0u);
    for (size_t i = 0; i < 64u; ++i) {
        texPixels[i * 4u + 0u] = 64u;
        texPixels[i * 4u + 1u] = 192u;
        texPixels[i * 4u + 2u] = 32u;
        texPixels[i * 4u + 3u] = 255u;
    }

    const auto stgRes = backend->AcquireUploadStaging(512u, 256u);
    ASSERT_TRUE(std::holds_alternative<UploadStaging>(stgRes)) << std::get<FrameError>(stgRes).message;
    const auto stg = std::get<UploadStaging>(stgRes);
    std::memcpy(stg.cpuPtr, uploadBufBytes.data(), uploadBufBytes.size());
    std::memcpy(stg.cpuPtr + 256u, texPixels.data(), texPixels.size());
    std::array<UploadCommand, 2> uploadCmds{};
    uploadCmds[0].kind          = UploadCommandKind::BUFFER;
    uploadCmds[0].stagingToken  = stg.token;
    uploadCmds[0].stagingOffset = 0u;
    uploadCmds[0].byteSize      = uploadBufBytes.size();
    uploadCmds[0].dstBuffer     = gpuUploaded;
    uploadCmds[0].dstOffset     = 0u;
    uploadCmds[1].kind          = UploadCommandKind::IMAGE;
    uploadCmds[1].stagingToken  = stg.token;
    uploadCmds[1].stagingOffset = 256u;
    uploadCmds[1].byteSize      = texPixels.size();
    uploadCmds[1].dstImage      = texImg;
    uploadCmds[1].imageExtent   = {8u, 8u, 1u};
    uploadCmds[1].rowPitch      = 32u;
    const auto uploadSerialRes  = backend->SubmitUploads(uploadCmds, QueueClass::TRANSFER);
    ASSERT_TRUE(std::holds_alternative<SyncPoint>(uploadSerialRes)) << std::get<FrameError>(uploadSerialRes).message;

    // Pure-handle graph: Copy hostSrc->transient -> Compute(uploaded+copied)->gpuComputeOut -> Raster(sample tex)->copy->gpuPixelOut.
    constexpr uint64_t kGraphId = 101u;
    FrameGraphData     data;
    data.shaders.push_back({csAdd, csRefl});
    data.shaders.push_back({rsTex, rsRefl});
    data.samplers.push_back({sampler, smpDesc});

    auto pushBuf = [&](BufferHandle h, BufferUsageFlags usage, uint64_t size, bool init, CopyBufferState s0, CopyBufferState s1) {
        FrameGraphBuffer b;
        b.buffer      = h;
        b.usage       = usage;
        b.size        = size;
        b.initialized = init;
        b.initial     = s0;
        b.final       = s1;
        data.buffers.push_back(std::move(b));
    };
    pushBuf(hostSrc, BufferUsageFlagBit::TRANSFER_SRC, 64u, true, CopyBufferState::HOST_WRITE, CopyBufferState::HOST_WRITE);
    {
        FrameGraphBuffer transientCopied;
        transientCopied.usage = BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::STORAGE;
        transientCopied.size  = 64u;
        transientCopied.transient =
            Buffer::Descriptor{64u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::STORAGE, MemoryType::GPU_ONLY};
        data.buffers.push_back(std::move(transientCopied));
    }
    pushBuf(gpuUploaded, BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST, 64u, true, CopyBufferState::COMMON, CopyBufferState::COMMON);
    pushBuf(gpuComputeOut, BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_SRC, 64u, false, CopyBufferState::COMMON,
            CopyBufferState::COPY_SOURCE);
    pushBuf(gpuPixelOut, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, 256u, false, CopyBufferState::COMMON,
            CopyBufferState::COPY_SOURCE);

    FrameGraphImage fgTex;
    fgTex.image                  = texImg;
    fgTex.descriptor.imageType   = ImageType::IMAGE_2D;
    fgTex.descriptor.format      = PixelFormat::RGBA8_UNORM;
    fgTex.descriptor.extent      = {8u, 8u, 1u};
    fgTex.descriptor.usage       = texDesc.usage;
    fgTex.initial                = ImageLayout::SHADER_READ_ONLY;
    fgTex.final                  = ImageLayout::SHADER_READ_ONLY;
    fgTex.initialized            = true;
    data.images.push_back(std::move(fgTex));

    FrameGraphImage fgColor;
    fgColor.transient            = true;
    fgColor.initial              = ImageLayout::UNDEFINED;
    fgColor.final                = ImageLayout::GENERAL;
    fgColor.descriptor.imageType = ImageType::IMAGE_2D;
    fgColor.descriptor.format    = PixelFormat::RGBA8_UNORM;
    fgColor.descriptor.extent    = {8u, 8u, 1u};
    fgColor.descriptor.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
    data.images.push_back(std::move(fgColor));

    // Pass 0: copy hostSrc -> transientCopied.
    data.passes.push_back(BufferCopyPass{{kGraphId, 0u}, {kGraphId, 1u}, 0u, 0u, 16u});

    // Pass 1: compute add uploaded + copied -> gpuComputeOut.
    {
        FrameComputePass cs;
        cs.shader   = csAdd;
        cs.dispatch = CmdDispatch{4u, 1u, 1u};
        ComputeBindingDraft draft;
        draft.buffers.push_back({0u, 0u, {{kGraphId, 2u}, 0u, 16u}, 0u, FrameAccessMode::READ});
        draft.buffers.push_back({0u, 1u, {{kGraphId, 1u}, 0u, 16u}, 0u, FrameAccessMode::READ});
        draft.buffers.push_back({0u, 2u, {{kGraphId, 3u}, 0u, 16u}, 0u, FrameAccessMode::WRITE});
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(cs, std::move(draft))));
        data.passes.push_back(std::move(cs));
    }

    // Pass 2: raster sample uploaded texture -> transient color target.
    {
        FrameRasterPass rp;
        rp.color = {kGraphId, 1u};
        rp.load  = LoadOp::CLEAR;
        rp.store = StoreOp::STORE;
        RasterDraw draw;
        draw.shader  = rsTex;
        draw.command = {3u, 1u, 0u, 0u};
        draw.scissor = {{0, 0}, {8u, 8u}};
        RasterBindingDraft draft;
        draft.images.push_back({0u, 0u, {kGraphId, 0u}, {}});
        draft.samplers.push_back({0u, 1u, sampler});
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, *rsRefl, std::move(draft))));
        rp.draws.push_back(std::move(draw));
        data.passes.push_back(std::move(rp));
    }

    // Pass 3: copy rendered image -> gpuPixelOut.
    {
        BufferImageCopyPass copy;
        copy.buffer             = {kGraphId, 4u};
        copy.image              = {kGraphId, 1u};
        copy.direction          = ImageCopyDirection::IMAGE_TO_BUFFER;
        copy.region.imageExtent = {8u, 8u, 1u};
        copy.region.subRange    = {0u, 0u, 1u, AspectFlagBit::COLOR_BIT};
        data.passes.push_back(std::move(copy));
    }

    data.exports.push_back({{kGraphId, 3u}, 0u, 16u});
    data.exports.push_back({{kGraphId, 4u}, 0u, 256u});

    const auto graph = std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data));

    std::array<ReadbackRequest, 2> readbacks{};
    readbacks[0].requestId = 1001u;
    readbacks[0].kind      = ReadbackKind::BUFFER;
    readbacks[0].buffer    = gpuComputeOut;
    readbacks[0].offset    = 0u;
    readbacks[0].size      = 16u;

    readbacks[1].requestId = 1002u;
    readbacks[1].kind      = ReadbackKind::BUFFER;
    readbacks[1].buffer    = gpuPixelOut;
    readbacks[1].offset    = 0u;
    readbacks[1].size      = 256u;

    const auto completion = RunSingleFrame(graph, readbacks);
    ASSERT_EQ(completion.status, FrameCompletionStatus::COMPLETE);

    const auto completedRb = frameContext->ConsumeReadbacks();
    ASSERT_EQ(completedRb.size(), 2u);
    for (const auto &rb : completedRb) {
        ASSERT_TRUE(rb.succeeded) << rb.error.message;
        if (rb.requestId == 1001u) {
            ASSERT_EQ(rb.payload.size(), 16u);
            std::array<uint32_t, 4> got{};
            std::memcpy(got.data(), rb.payload.data(), sizeof(got));
            EXPECT_EQ(got, (std::array<uint32_t, 4>{11u, 22u, 33u, 44u}));
        } else if (rb.requestId == 1002u) {
            ASSERT_EQ(rb.payload.size(), 256u);
            for (size_t p = 0; p < 64u; ++p) {
                EXPECT_EQ(rb.payload[p * 4u + 0u], 64u) << "pixel=" << p;
                EXPECT_EQ(rb.payload[p * 4u + 1u], 192u) << "pixel=" << p;
                EXPECT_EQ(rb.payload[p * 4u + 2u], 32u) << "pixel=" << p;
                EXPECT_EQ(rb.payload[p * 4u + 3u], 255u) << "pixel=" << p;
            }
        } else {
            ADD_FAILURE() << "Unexpected readback id " << rb.requestId;
        }
    }
}

TEST_P(Stage1GpuBackendNativeTest, SplitLifecycleBorrowedThreadPoolAndAsyncOsWakeupWithoutSpinPolling)
{
    const auto csOffset = OwnComputeShader(kComputeOffsetSource);
    const auto rsSolid  = OwnRasterShader(kSolidQuadSource);
    ASSERT_TRUE(csOffset.IsValid() && rsSolid.IsValid());
    const auto csRefl = backend->GetShaderReflection(csOffset);
    const auto rsRefl = backend->GetShaderReflection(rsSolid);
    ASSERT_TRUE(csRefl && rsRefl);

    const auto gpuOut =
        OwnBuffer({64u, BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY, "wakeupOut"});

    auto externalPoolRes = ScopedRenderWorkerPool::Create(2);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<ScopedRenderWorkerPool>>(externalPoolRes));
    auto externalPool = std::move(std::get<std::unique_ptr<ScopedRenderWorkerPool>>(externalPoolRes));
    std::mutex              wakeMutex;
    std::condition_variable wakeCv;
    std::atomic<uint32_t>   wakeupCount{0u};

    frameContext->SetCompletionNotify([&]() {
        {
            std::lock_guard lock(wakeMutex);
            wakeupCount.fetch_add(1u, std::memory_order_release);
        }
        wakeCv.notify_all();
    });

    const auto slotRes = frameContext->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
    const auto slot = std::get<BackendFrameSlot>(slotRes);

    const auto sliceRes = frameContext->AllocateFrameUpload(slot, 1024u, 256u);
    ASSERT_TRUE(std::holds_alternative<BackendUploadSlice>(sliceRes));
    const auto slice = std::get<BackendUploadSlice>(sliceRes);
    ASSERT_TRUE(slice.buffer.IsValid());
    ASSERT_NE(slice.cpuPtr, nullptr);
    EXPECT_EQ(slice.offset % 256u, 0u);

    const std::array<uint32_t, 4> inputVals{101u, 202u, 303u, 404u};
    std::memcpy(slice.cpuPtr, inputVals.data(), sizeof(inputVals));

    const auto uploadBufDesc = backend->GetBufferDesc(slice.buffer);
    ASSERT_TRUE(uploadBufDesc.has_value());

    constexpr uint64_t kGraphId = 202u;
    FrameGraphData     data;
    data.shaders.push_back({csOffset, csRefl});
    data.shaders.push_back({rsSolid, rsRefl});

    FrameGraphBuffer gUp;
    gUp.buffer            = slice.buffer;
    gUp.usage             = uploadBufDesc->usage;
    gUp.size              = uploadBufDesc->size;
    gUp.initial           = CopyBufferState::HOST_WRITE;
    gUp.final             = CopyBufferState::HOST_WRITE;
    gUp.initializedRanges = {{slice.offset, 16u}};
    data.buffers.push_back(std::move(gUp));

    FrameGraphBuffer gMid;
    gMid.usage     = BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::STORAGE;
    gMid.size      = 64u;
    gMid.transient = Buffer::Descriptor{64u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::STORAGE, MemoryType::GPU_ONLY};
    data.buffers.push_back(std::move(gMid));

    FrameGraphBuffer gOut;
    gOut.buffer  = gpuOut;
    gOut.usage   = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_SRC;
    gOut.size    = 64u;
    gOut.initial = CopyBufferState::COMMON;
    gOut.final   = CopyBufferState::COPY_SOURCE;
    data.buffers.push_back(std::move(gOut));

    FrameGraphImage fgColor;
    fgColor.transient            = true;
    fgColor.initial              = ImageLayout::UNDEFINED;
    fgColor.final                = ImageLayout::GENERAL;
    fgColor.descriptor.imageType = ImageType::IMAGE_2D;
    fgColor.descriptor.format    = PixelFormat::RGBA8_UNORM;
    fgColor.descriptor.extent    = {16u, 16u, 1u};
    fgColor.descriptor.usage     = ImageUsageFlagBit::RENDER_TARGET;
    data.images.push_back(std::move(fgColor));

    data.passes.push_back(BufferCopyPass{{kGraphId, 0u}, {kGraphId, 1u}, slice.offset, 0u, 16u});

    {
        FrameComputePass cs;
        cs.shader   = csOffset;
        cs.dispatch = CmdDispatch{4u, 1u, 1u};
        ComputeBindingDraft draft;
        draft.buffers.push_back({0u, 0u, {{kGraphId, 1u}, 0u, 16u}, 0u, FrameAccessMode::READ});
        draft.buffers.push_back({0u, 1u, {{kGraphId, 2u}, 0u, 16u}, 0u, FrameAccessMode::WRITE});
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(cs, std::move(draft))));
        data.passes.push_back(std::move(cs));
    }

    // 64 draws so borrowed ThreadPool(2) executes genuine parallel encoding chunks.
    {
        FrameRasterPass rp;
        rp.color      = {kGraphId, 0u};
        rp.load       = LoadOp::CLEAR;
        rp.store      = StoreOp::STORE;
        rp.sideEffect = true;
        for (uint32_t d = 0; d < 64u; ++d) {
            RasterDraw draw;
            draw.shader  = rsSolid;
            draw.command = {3u, 1u, 0u, 0u};
            draw.scissor = {{0, 0}, {16u, 16u}};
            rp.draws.push_back(std::move(draw));
        }
        data.passes.push_back(std::move(rp));
    }
    data.exports.push_back({{kGraphId, 2u}, 0u, 16u});

    const auto graph   = std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data));
    auto       compRes = frameContext->Compile(slot, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compRes));
    auto       compiled = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compRes));
    const auto dispRes  = frameContext->Dispatch(compiled, &externalPool->View());
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispRes));
    auto collRes = CollectEncode(std::get<EncodingTicket>(dispRes));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collRes));
    auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collRes));

    ReadbackRequest rb{};
    rb.requestId = 2001u;
    rb.kind      = ReadbackKind::BUFFER;
    rb.buffer    = gpuOut;
    rb.offset    = 0u;
    rb.size      = 16u;

    const uint32_t wakeupsBeforeSubmit = wakeupCount.load(std::memory_order_acquire);
    const auto     subRes              = frameContext->Submit(recorded, {}, std::span<const ReadbackRequest>(&rb, 1));
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(subRes));
    const auto token = std::get<SubmissionAccepted>(subRes).token;

    // Wait purely on OS-native wakeup callback via condition_variable (zero spin loop).
    std::array<FrameCompletion, 1> completed{};
    size_t                         gotCount = 0u;
    const auto                     deadline = std::chrono::steady_clock::now() + 5s;
    uint32_t                       observed = wakeupsBeforeSubmit;
    while (gotCount == 0u && std::chrono::steady_clock::now() < deadline) {
        std::unique_lock lock(wakeMutex);
        const bool       woke = wakeCv.wait_until(lock, deadline, [&]() { return wakeupCount.load(std::memory_order_acquire) > observed; });
        observed              = wakeupCount.load(std::memory_order_acquire);
        lock.unlock();
        if (!woke) {
            break;
        }
        gotCount = frameContext->PollCompleted(completed);
    }

    EXPECT_GT(wakeupCount.load(std::memory_order_acquire), wakeupsBeforeSubmit);
    ASSERT_EQ(gotCount, 1u);
    EXPECT_EQ(completed[0].status, FrameCompletionStatus::COMPLETE);
    EXPECT_EQ(completed[0].token, token);
    EXPECT_GE(completed[0].telemetry.livePasses, 3u);

    const auto rbs = frameContext->ConsumeReadbacks();
    ASSERT_EQ(rbs.size(), 1u);
    ASSERT_TRUE(rbs[0].succeeded);
    ASSERT_EQ(rbs[0].payload.size(), 16u);
    std::array<uint32_t, 4> outVals{};
    std::memcpy(outVals.data(), rbs[0].payload.data(), sizeof(outVals));
    EXPECT_EQ(outVals, (std::array<uint32_t, 4>{108u, 209u, 310u, 411u}));
}

TEST_P(Stage1GpuBackendNativeTest, CancelEncodeRetrySameSlotAndDiscardFrameSlotRecycle)
{
    const auto csOffset = OwnComputeShader(kComputeOffsetSource);
    const auto rsSolid  = OwnRasterShader(kSolidQuadSource);
    ASSERT_TRUE(csOffset.IsValid() && rsSolid.IsValid());
    const auto csRefl = backend->GetShaderReflection(csOffset);
    const auto rsRefl = backend->GetShaderReflection(rsSolid);

    const auto hostSrc = OwnBuffer({64u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU});
    const auto gpuOut  = OwnBuffer({64u, BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY});

    const std::array<uint32_t, 4> inVals{10u, 20u, 30u, 40u};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->WriteHostBuffer(hostSrc, 0u, std::as_bytes(std::span{inVals}))));

    auto buildGraph = [&](uint64_t gid) {
        FrameGraphData data;
        data.shaders.push_back({csOffset, csRefl});
        data.shaders.push_back({rsSolid, rsRefl});

        FrameGraphBuffer gSrc;
        gSrc.buffer      = hostSrc;
        gSrc.usage       = BufferUsageFlagBit::TRANSFER_SRC;
        gSrc.size        = 64u;
        gSrc.initial     = CopyBufferState::HOST_WRITE;
        gSrc.final       = CopyBufferState::HOST_WRITE;
        gSrc.initialized = true;
        data.buffers.push_back(std::move(gSrc));

        FrameGraphBuffer gMid;
        gMid.usage     = BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::STORAGE;
        gMid.size      = 64u;
        gMid.transient = Buffer::Descriptor{64u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::STORAGE, MemoryType::GPU_ONLY};
        data.buffers.push_back(std::move(gMid));

        FrameGraphBuffer gOut;
        gOut.buffer  = gpuOut;
        gOut.usage   = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_SRC;
        gOut.size    = 64u;
        gOut.initial = CopyBufferState::COMMON;
        gOut.final   = CopyBufferState::COPY_SOURCE;
        data.buffers.push_back(std::move(gOut));

        FrameGraphImage fgColor;
        fgColor.transient            = true;
        fgColor.initial              = ImageLayout::UNDEFINED;
        fgColor.final                = ImageLayout::GENERAL;
        fgColor.descriptor.imageType = ImageType::IMAGE_2D;
        fgColor.descriptor.format    = PixelFormat::RGBA8_UNORM;
        fgColor.descriptor.extent    = {16u, 16u, 1u};
        fgColor.descriptor.usage     = ImageUsageFlagBit::RENDER_TARGET;
        data.images.push_back(std::move(fgColor));

        data.passes.push_back(BufferCopyPass{{gid, 0u}, {gid, 1u}, 0u, 0u, 16u});
        {
            FrameComputePass cs;
            cs.shader   = csOffset;
            cs.dispatch = CmdDispatch{4u, 1u, 1u};
            ComputeBindingDraft draft;
            draft.buffers.push_back({0u, 0u, {{gid, 1u}, 0u, 16u}, 0u, FrameAccessMode::READ});
            draft.buffers.push_back({0u, 1u, {{gid, 2u}, 0u, 16u}, 0u, FrameAccessMode::WRITE});
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(cs, std::move(draft))));
            data.passes.push_back(std::move(cs));
        }
        {
            FrameRasterPass rp;
            rp.color      = {gid, 0u};
            rp.load       = LoadOp::CLEAR;
            rp.sideEffect = true;
            for (uint32_t d = 0; d < 96u; ++d) {
                RasterDraw draw;
                draw.shader  = rsSolid;
                draw.command = {3u, 1u, 0u, 0u};
                draw.scissor = {{0, 0}, {16u, 16u}};
                rp.draws.push_back(std::move(draw));
            }
            data.passes.push_back(std::move(rp));
        }
        data.exports.push_back({{gid, 2u}, 0u, 16u});
        return std::make_shared<const FrozenFrameGraph>(gid, std::move(data));
    };

    auto poolRes = ScopedRenderWorkerPool::Create(2);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<ScopedRenderWorkerPool>>(poolRes));
    auto            pool  = std::move(std::get<std::unique_ptr<ScopedRenderWorkerPool>>(poolRes));
    const auto      slot0 = std::get<BackendFrameSlot>(frameContext->BeginSlot());

    // First attempt: dispatch onto worker pool and immediately cancel.
    auto comp1 = frameContext->Compile(slot0, buildGraph(301u));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(comp1));
    auto       compiled1 = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(comp1));
    const auto disp1     = frameContext->Dispatch(compiled1, &pool->View());
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(disp1));
    const auto ticket1 = std::get<EncodingTicket>(disp1);
    (void)frameContext->Cancel(ticket1);
    (void)CollectEncode(ticket1);

    // Retry compile + dispatch + submit cleanly on the EXACT SAME BackendFrameSlot.
    auto comp2 = frameContext->Compile(slot0, buildGraph(302u));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(comp2))
        << (std::holds_alternative<FrameError>(comp2) ? std::get<FrameError>(comp2).message : "no-work");
    auto       compiled2 = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(comp2));
    const auto disp2     = frameContext->Dispatch(compiled2, &pool->View());
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(disp2));
    auto coll2 = CollectEncode(std::get<EncodingTicket>(disp2));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(coll2));
    auto recorded2 = std::move(std::get<std::unique_ptr<RecordedFrame>>(coll2));

    ReadbackRequest rb{};
    rb.requestId = 3001u;
    rb.kind      = ReadbackKind::BUFFER;
    rb.buffer    = gpuOut;
    rb.offset    = 0u;
    rb.size      = 16u;

    const auto sub2 = frameContext->Submit(recorded2, {}, std::span<const ReadbackRequest>(&rb, 1));
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(sub2));
    frameContext->WaitIdle();

    std::array<FrameCompletion, 2> done{};
    ASSERT_EQ(frameContext->PollCompleted(done), 1u);
    EXPECT_EQ(done[0].status, FrameCompletionStatus::COMPLETE);
    const auto rbs = frameContext->ConsumeReadbacks();
    ASSERT_EQ(rbs.size(), 1u);
    ASSERT_TRUE(rbs[0].succeeded);
    std::array<uint32_t, 4> got{};
    std::memcpy(got.data(), rbs[0].payload.data(), sizeof(got));
    EXPECT_EQ(got, (std::array<uint32_t, 4>{17u, 27u, 37u, 47u}));

    // Discard recycles slots cleanly across > inflightFrames cycles without hitting FrameBusy.
    uint64_t prevGenForSlot0 = 0u;
    for (uint32_t cycle = 0; cycle < 6u; ++cycle) {
        const auto sRes = frameContext->BeginSlot();
        ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(sRes)) << "cycle=" << cycle;
        const auto s = std::get<BackendFrameSlot>(sRes);
        if (s.slot == 0u) {
            EXPECT_GT(s.generation, prevGenForSlot0);
            prevGenForSlot0 = s.generation;
        }
        ASSERT_TRUE(std::holds_alternative<BackendUploadSlice>(frameContext->AllocateFrameUpload(s, 512u, 256u)));
        auto c = frameContext->Compile(s, buildGraph(310u + cycle));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(c));
        std::get<std::unique_ptr<BackendCompiledFrame>>(c).reset();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(s)));
    }
}

TEST_P(Stage1GpuBackendNativeTest, GpuProfilingAndTransientAliasingHeapVsObjectBitExactness)
{
    const auto rsSolid = OwnRasterShader(kSolidQuadSource);
    const auto rsTex   = OwnRasterShader(kSampleTexSource);
    ASSERT_TRUE(rsSolid.IsValid() && rsTex.IsValid());
    const auto solidRefl = backend->GetShaderReflection(rsSolid);
    const auto texRefl   = backend->GetShaderReflection(rsTex);

    BackendSamplerDesc smpDesc{};
    smpDesc.minFilter  = Filter::NEAREST;
    smpDesc.magFilter  = Filter::NEAREST;
    smpDesc.mipmapMode = MipFilter::NEAREST;
    const auto sampler = OwnSampler(smpDesc);

    constexpr uint32_t kDim       = 256u;
    constexpr uint64_t kImageSize = uint64_t(kDim) * kDim * 4u;
    const auto         gpuOut     = OwnBuffer({kImageSize, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY});

    auto buildChainGraph = [&](uint64_t gid) {
        FrameGraphData data;
        data.shaders.push_back({rsSolid, solidRefl});
        data.shaders.push_back({rsTex, texRefl});
        data.samplers.push_back({sampler, smpDesc});

        FrameGraphBuffer outBuf;
        outBuf.buffer  = gpuOut;
        outBuf.usage   = BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC;
        outBuf.size    = kImageSize;
        outBuf.initial = CopyBufferState::COMMON;
        outBuf.final   = CopyBufferState::COPY_SOURCE;
        data.buffers.push_back(std::move(outBuf));

        // 4 sequential 256x256 transient targets with differing formats/usages so OBJECT cannot alias while HEAP packs T2/T3 onto T0/T1.
        const std::array<PixelFormat, 4>     formats = {PixelFormat::RGBA8_UNORM, PixelFormat::RGBA16_SFLOAT, PixelFormat::BGRA8_UNORM,
                                                        PixelFormat::RGBA8_UNORM};
        const std::array<ImageUsageFlags, 4> usages  = {
            ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED,
            ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED,
            ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED,
            ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC,
        };
        for (uint32_t i = 0; i < 4u; ++i) {
            FrameGraphImage t;
            t.transient            = true;
            t.initial              = ImageLayout::UNDEFINED;
            t.final                = ImageLayout::GENERAL;
            t.descriptor.imageType = ImageType::IMAGE_2D;
            t.descriptor.format    = formats[i];
            t.descriptor.extent    = {kDim, kDim, 1u};
            t.descriptor.usage     = usages[i];
            data.images.push_back(std::move(t));
        }

        // Pass 0: render solid color into T0.
        {
            FrameRasterPass p0;
            p0.color        = {gid, 0u};
            p0.load         = LoadOp::CLEAR;
            p0.profileLabel = "stage1.chain0";
            RasterDraw draw;
            draw.shader  = rsSolid;
            draw.command = {3u, 1u, 0u, 0u};
            draw.scissor = {{0, 0}, {kDim, kDim}};
            p0.draws.push_back(std::move(draw));
            data.passes.push_back(std::move(p0));
        }

        // Passes 1..3: sample T(i-1) into T(i).
        for (uint32_t i = 1u; i < 4u; ++i) {
            FrameRasterPass pi;
            pi.color        = {gid, i};
            pi.load         = LoadOp::CLEAR;
            pi.profileLabel = "stage1.chain" + std::to_string(i);
            RasterDraw draw;
            draw.shader  = rsTex;
            draw.command = {3u, 1u, 0u, 0u};
            draw.scissor = {{0, 0}, {kDim, kDim}};
            RasterBindingDraft draft;
            draft.images.push_back({0u, 0u, {gid, i - 1u}, {}});
            draft.samplers.push_back({0u, 1u, sampler});
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, *texRefl, std::move(draft))));
            pi.draws.push_back(std::move(draw));
            data.passes.push_back(std::move(pi));
        }

        BufferImageCopyPass copy;
        copy.buffer             = {gid, 0u};
        copy.image              = {gid, 3u};
        copy.direction          = ImageCopyDirection::IMAGE_TO_BUFFER;
        copy.region.imageExtent = {kDim, kDim, 1u};
        copy.region.subRange    = {0u, 0u, 1u, AspectFlagBit::COLOR_BIT};
        copy.profileLabel       = "stage1.readbackCopy";
        data.passes.push_back(std::move(copy));

        data.exports.push_back({{gid, 0u}, 0u, kImageSize});
        return std::make_shared<const FrozenFrameGraph>(gid, std::move(data));
    };

    ReadbackRequest rb{};
    rb.requestId = 4001u;
    rb.kind      = ReadbackKind::BUFFER;
    rb.buffer    = gpuOut;
    rb.offset    = 0u;
    rb.size      = kImageSize;

    // Enable GPU profiling and run OBJECT mode baseline.
    EXPECT_TRUE(InvokeToggle([&] { return frameContext->SetGpuProfilingEnabled(true); }));
    EXPECT_TRUE(frameContext->IsGpuProfilingEnabled());
    EXPECT_TRUE(InvokeToggle([&] { return backend->SetTransientAliasingMode(TransientAliasingMode::OBJECT); }));
    EXPECT_EQ(backend->GetTransientAliasingMode(), TransientAliasingMode::OBJECT);

    const auto objComp = RunSingleFrame(buildChainGraph(401u), std::span<const ReadbackRequest>(&rb, 1));
    ASSERT_EQ(objComp.status, FrameCompletionStatus::COMPLETE);
    const auto *profile = std::get_if<FrameGpuProfile>(&objComp.gpuProfile);
    ASSERT_NE(profile, nullptr);
    EXPECT_GE(profile->intervals.size(), 4u);
    for (const auto &interval : profile->intervals) {
        EXPECT_GE(interval.milliseconds, 0.0);
    }

    const auto objRbs = frameContext->ConsumeReadbacks();
    ASSERT_EQ(objRbs.size(), 1u);
    ASSERT_TRUE(objRbs[0].succeeded);
    const std::vector<uint8_t> objectBytes = objRbs[0].payload;
    ASSERT_EQ(objectBytes.size(), kImageSize);

    // Switch to HEAP aliasing mode and reject END sentinel.
    EXPECT_TRUE(InvokeToggle([&] { return backend->SetTransientAliasingMode(TransientAliasingMode::HEAP); }));
    EXPECT_EQ(backend->GetTransientAliasingMode(), TransientAliasingMode::HEAP);
    using AliasRet = decltype(backend->SetTransientAliasingMode(TransientAliasingMode::END));
    if constexpr (!std::is_void_v<AliasRet>) {
        EXPECT_FALSE(InvokeToggle([&] { return backend->SetTransientAliasingMode(TransientAliasingMode::END); }));
    } else {
        backend->SetTransientAliasingMode(TransientAliasingMode::END);
    }
    EXPECT_EQ(backend->GetTransientAliasingMode(), TransientAliasingMode::HEAP);

    // Run 2 HEAP frames to observe steady-state placement aliasing and verify bit-exact output.
    (void)RunSingleFrame(buildChainGraph(402u), {});
    const auto heapComp = RunSingleFrame(buildChainGraph(403u), std::span<const ReadbackRequest>(&rb, 1));
    ASSERT_EQ(heapComp.status, FrameCompletionStatus::COMPLETE);

    const auto heapRbs = frameContext->ConsumeReadbacks();
    ASSERT_EQ(heapRbs.size(), 1u);
    ASSERT_TRUE(heapRbs[0].succeeded);
    EXPECT_EQ(heapRbs[0].payload, objectBytes);

    if (backend->GetCapabilities().supportsTransientHeapAliasing) {
        EXPECT_EQ(objComp.telemetry.transientHeapBlocks, 0u);
        EXPECT_GT(heapComp.telemetry.transientLogicalBytes, 0u);
        EXPECT_LT(heapComp.telemetry.transientPhysicalBytes, heapComp.telemetry.transientLogicalBytes);
    }

    // Disabling profiling yields monostate gpuProfile on subsequent frame.
    EXPECT_TRUE(InvokeToggle([&] { return frameContext->SetGpuProfilingEnabled(false); }));
    EXPECT_FALSE(frameContext->IsGpuProfilingEnabled());
    const auto noProfComp = RunSingleFrame(buildChainGraph(404u), {});
    ASSERT_EQ(noProfComp.status, FrameCompletionStatus::COMPLETE);
    EXPECT_TRUE(std::holds_alternative<std::monostate>(noProfComp.gpuProfile));
}

TEST_P(Stage1GpuBackendNativeTest, UnifiedBindlessLifecycleAnd320DrawSamplerDeduplicationInSameGraph)
{
    const auto &caps = backend->GetCapabilities();

    // Exercise BindlessHandle registration, usage mismatch rejection, unregister, and generational reuse.
    const auto blStorageBuf = OwnBuffer({512u, BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_ONLY});
    const auto blCopyOnly   = OwnBuffer({256u, BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_ONLY});

    BackendImageDesc sampledImgDesc{};
    sampledImgDesc.format = PixelFormat::RGBA8_UNORM;
    sampledImgDesc.extent = {8u, 8u, 1u};
    sampledImgDesc.usage  = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
    const auto blSampledImg = OwnImage(sampledImgDesc);

    BackendImageDesc storageImgDesc = sampledImgDesc;
    storageImgDesc.usage            = ImageUsageFlagBit::STORAGE | ImageUsageFlagBit::SAMPLED;
    const auto blStorageImg         = OwnImage(storageImgDesc);

    const auto blSampler = OwnSampler(BackendSamplerDesc{});

    if (caps.bindless != BindlessCapability::NONE) {
        EXPECT_GT(caps.maxBindlessResources, 0u);
        EXPECT_GT(caps.maxBindlessSamplers, 0u);
        if (backend->GetAPI() == API::DX12) {
            EXPECT_EQ(caps.bindless, BindlessCapability::INDEX_HEAP);
            EXPECT_LE(caps.maxBindlessSamplers, 128u);
        }

        // Reject invalid usage and out-of-range buffer sub-slice.
        EXPECT_TRUE(std::holds_alternative<FrameError>(backend->RegisterBindlessImage(blSampledImg, BindlessResourceKind::STORAGE_IMAGE)));
        EXPECT_TRUE(std::holds_alternative<FrameError>(backend->RegisterBindlessBuffer(blCopyOnly, BindlessResourceKind::STORAGE_BUFFER)));
        EXPECT_TRUE(
            std::holds_alternative<FrameError>(backend->RegisterBindlessBuffer(blStorageBuf, BindlessResourceKind::STORAGE_BUFFER, 256u, 512u)));

        const auto hImg = std::get<BindlessHandle>(backend->RegisterBindlessImage(blSampledImg, BindlessResourceKind::SAMPLED_IMAGE));
        const auto hSto = std::get<BindlessHandle>(backend->RegisterBindlessImage(blStorageImg, BindlessResourceKind::STORAGE_IMAGE));
        const auto hBuf = std::get<BindlessHandle>(backend->RegisterBindlessBuffer(blStorageBuf, BindlessResourceKind::STORAGE_BUFFER, 0u, 256u));
        const auto hSmp = std::get<BindlessHandle>(backend->RegisterBindlessSampler(blSampler));

        // Unregister, reject double-unregister, and re-register into reclaimed slot with incremented generation.
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->UnregisterBindless(hImg)));
        EXPECT_TRUE(std::holds_alternative<FrameError>(backend->UnregisterBindless(hImg)));
        const auto hImg2 = std::get<BindlessHandle>(backend->RegisterBindlessImage(blSampledImg, BindlessResourceKind::SAMPLED_IMAGE));
        EXPECT_EQ(hImg2.index, hImg.index);
        EXPECT_EQ(hImg2.generation, hImg.generation + 1u);

        ownedBindless.push_back(hImg2);
        ownedBindless.push_back(hSto);
        ownedBindless.push_back(hBuf);
        ownedBindless.push_back(hSmp);
    }

    // Issue 320 draws x 4 shared samplers = 1280 raw sampler bindings per frame across 2 concurrent in-flight slots (2560 > 2048 DX12 limit).
    const auto rsDedup = OwnRasterShader(kSamplerDedupSource);
    ASSERT_TRUE(rsDedup.IsValid());
    const auto dedupRefl = backend->GetShaderReflection(rsDedup);
    ASSERT_NE(dedupRefl, nullptr);

    constexpr uint32_t kDrawCount = 320u;
    constexpr uint64_t kUboStride = 256u;
    constexpr uint64_t kUboTotal  = uint64_t(kDrawCount) * kUboStride;
    const auto         uboBuf     = OwnBuffer({kUboTotal, BufferUsageFlagBit::UNIFORM | BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_ONLY});
    const std::array<BufferHandle, 2> pixelOut = {
        OwnBuffer({256u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY}),
        OwnBuffer({256u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY}),
    };

    std::vector<uint8_t> uboBytes(static_cast<size_t>(kUboTotal), 0u);
    for (uint32_t i = 0; i < kDrawCount; ++i) {
        const std::array<float, 4> tint = (i + 1u == kDrawCount) ? std::array<float, 4>{1.f, 1.f, 1.f, 1.f}
                                                                 : std::array<float, 4>{0.5f, 0.5f, 0.5f, 1.f};
        std::memcpy(uboBytes.data() + i * kUboStride, tint.data(), sizeof(tint));
    }

    std::vector<uint8_t> texPixels(8u * 8u * 4u, 0u);
    for (size_t p = 0; p < 64u; ++p) {
        texPixels[p * 4u + 0u] = 32u;
        texPixels[p * 4u + 1u] = 128u;
        texPixels[p * 4u + 2u] = 224u;
        texPixels[p * 4u + 3u] = 255u;
    }
    const auto assetStgRes = backend->AcquireUploadStaging(kUboTotal + texPixels.size(), 512u);
    ASSERT_TRUE(std::holds_alternative<UploadStaging>(assetStgRes));
    const auto assetStg = std::get<UploadStaging>(assetStgRes);
    std::memcpy(assetStg.cpuPtr, uboBytes.data(), uboBytes.size());
    std::memcpy(assetStg.cpuPtr + kUboTotal, texPixels.data(), texPixels.size());
    std::array<UploadCommand, 2> assetCmds{};
    assetCmds[0].kind          = UploadCommandKind::BUFFER;
    assetCmds[0].stagingToken  = assetStg.token;
    assetCmds[0].stagingOffset = 0u;
    assetCmds[0].byteSize      = uboBytes.size();
    assetCmds[0].dstBuffer     = uboBuf;
    assetCmds[0].dstOffset     = 0u;
    assetCmds[1].kind          = UploadCommandKind::IMAGE;
    assetCmds[1].stagingToken  = assetStg.token;
    assetCmds[1].stagingOffset = kUboTotal;
    assetCmds[1].byteSize      = texPixels.size();
    assetCmds[1].dstImage      = blSampledImg;
    assetCmds[1].imageExtent   = {8u, 8u, 1u};
    assetCmds[1].rowPitch      = 32u;
    ASSERT_TRUE(std::holds_alternative<SyncPoint>(backend->SubmitUploads(assetCmds, QueueClass::TRANSFER)));

    std::array<SamplerHandle, 4>      samplers{};
    std::array<BackendSamplerDesc, 4> samplerDescs{};
    for (uint32_t s = 0; s < 4u; ++s) {
        samplerDescs[s].minFilter    = Filter::NEAREST;
        samplerDescs[s].magFilter    = Filter::NEAREST;
        samplerDescs[s].mipmapMode   = MipFilter::NEAREST;
        samplerDescs[s].addressModeU = (s % 2u == 0u) ? WrapMode::CLAMP_TO_EDGE : WrapMode::REPEAT;
        samplerDescs[s].addressModeV = (s < 2u) ? WrapMode::CLAMP_TO_EDGE : WrapMode::REPEAT;
        samplers[s]                  = OwnSampler(samplerDescs[s]);
        ASSERT_TRUE(samplers[s].IsValid());
    }

    auto build320DrawGraph = [&](uint64_t gid, BufferHandle outHandle) {
        FrameGraphData data;
        data.shaders.push_back({rsDedup, dedupRefl});
        for (uint32_t s = 0; s < 4u; ++s) {
            data.samplers.push_back({samplers[s], samplerDescs[s]});
        }

        FrameGraphBuffer fgUbo;
        fgUbo.buffer      = uboBuf;
        fgUbo.usage       = BufferUsageFlagBit::UNIFORM | BufferUsageFlagBit::TRANSFER_DST;
        fgUbo.size        = kUboTotal;
        fgUbo.initial     = CopyBufferState::COMMON;
        fgUbo.final       = CopyBufferState::COMMON;
        fgUbo.initialized = true;
        data.buffers.push_back(std::move(fgUbo));

        FrameGraphBuffer fgOut;
        fgOut.buffer  = outHandle;
        fgOut.usage   = BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC;
        fgOut.size    = 256u;
        fgOut.initial = CopyBufferState::COMMON;
        fgOut.final   = CopyBufferState::COPY_SOURCE;
        data.buffers.push_back(std::move(fgOut));

        FrameGraphImage fgTex;
        fgTex.image                  = blSampledImg;
        fgTex.descriptor.imageType   = ImageType::IMAGE_2D;
        fgTex.descriptor.format      = PixelFormat::RGBA8_UNORM;
        fgTex.descriptor.extent      = {8u, 8u, 1u};
        fgTex.descriptor.usage       = sampledImgDesc.usage;
        fgTex.initial                = ImageLayout::SHADER_READ_ONLY;
        fgTex.final                  = ImageLayout::SHADER_READ_ONLY;
        fgTex.initialized            = true;
        data.images.push_back(std::move(fgTex));

        FrameGraphImage fgColor;
        fgColor.transient            = true;
        fgColor.initial              = ImageLayout::UNDEFINED;
        fgColor.final                = ImageLayout::GENERAL;
        fgColor.descriptor.imageType = ImageType::IMAGE_2D;
        fgColor.descriptor.format    = PixelFormat::RGBA8_UNORM;
        fgColor.descriptor.extent    = {8u, 8u, 1u};
        fgColor.descriptor.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
        data.images.push_back(std::move(fgColor));

        FrameRasterPass rp;
        rp.color = {gid, 1u};
        rp.load  = LoadOp::CLEAR;
        rp.store = StoreOp::STORE;
        rp.draws.reserve(kDrawCount);
        for (uint32_t i = 0; i < kDrawCount; ++i) {
            RasterDraw draw;
            draw.shader  = rsDedup;
            draw.command = {3u, 1u, 0u, 0u};
            draw.scissor = {{0, 0}, {8u, 8u}};
            RasterBindingDraft draft;
            draft.uniforms.push_back({0u, 0u, {{gid, 0u}, i * kUboStride, 16u}, 0u});
            draft.images.push_back({0u, 1u, {gid, 0u}, {}});
            draft.samplers.push_back({0u, 2u, samplers[0]});
            draft.samplers.push_back({0u, 3u, samplers[1]});
            draft.samplers.push_back({0u, 4u, samplers[2]});
            draft.samplers.push_back({0u, 5u, samplers[3]});
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, *dedupRefl, std::move(draft))));
            rp.draws.push_back(std::move(draw));
        }
        data.passes.push_back(std::move(rp));

        BufferImageCopyPass copy;
        copy.buffer             = {gid, 1u};
        copy.image              = {gid, 1u};
        copy.direction          = ImageCopyDirection::IMAGE_TO_BUFFER;
        copy.region.imageExtent = {8u, 8u, 1u};
        copy.region.subRange    = {0u, 0u, 1u, AspectFlagBit::COLOR_BIT};
        data.passes.push_back(std::move(copy));
        data.exports.push_back({{gid, 1u}, 0u, 256u});
        return std::make_shared<const FrozenFrameGraph>(gid, std::move(data));
    };

    // Submit 2 overlapping in-flight frames simultaneously (2560 raw sampler bindings) before draining.
    std::array<SubmissionToken, 2> tokens{};
    for (uint32_t f = 0; f < 2u; ++f) {
        const auto slotRes = frameContext->BeginSlot();
        ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
        const auto slot = std::get<BackendFrameSlot>(slotRes);

        auto comp = frameContext->Compile(slot, build320DrawGraph(500u + f, pixelOut[f]));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(comp))
            << (std::holds_alternative<FrameError>(comp) ? std::get<FrameError>(comp).message : "no-work");
        auto       compiled = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(comp));
        const auto disp     = frameContext->Dispatch(compiled, nullptr);
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(disp));
        auto coll = CollectEncode(std::get<EncodingTicket>(disp));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(coll));
        auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(coll));

        ReadbackRequest rb{};
        rb.requestId = 5000u + f;
        rb.kind      = ReadbackKind::BUFFER;
        rb.buffer    = pixelOut[f];
        rb.offset    = 0u;
        rb.size      = 256u;

        const auto sub = frameContext->Submit(recorded, {}, f == 1u ? std::span<const ReadbackRequest>(&rb, 1) : std::span<const ReadbackRequest>{});
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(sub));
        tokens[f] = std::get<SubmissionAccepted>(sub).token;
    }

    frameContext->WaitIdle();
    std::array<FrameCompletion, 4> done{};
    size_t                         totalDone = 0u;
    const auto                     deadline  = std::chrono::steady_clock::now() + 5s;
    while (totalDone < 2u && std::chrono::steady_clock::now() < deadline) {
        totalDone += frameContext->PollCompleted(std::span<FrameCompletion>(done).subspan(totalDone));
        std::this_thread::yield();
    }
    ASSERT_EQ(totalDone, 2u);
    EXPECT_EQ(done[0].status, FrameCompletionStatus::COMPLETE);
    EXPECT_EQ(done[1].status, FrameCompletionStatus::COMPLETE);

    const auto rbs = frameContext->ConsumeReadbacks();
    ASSERT_EQ(rbs.size(), 1u);
    ASSERT_TRUE(rbs[0].succeeded);
    ASSERT_EQ(rbs[0].payload.size(), 256u);
    EXPECT_NEAR(rbs[0].payload[0], 32u, 1u);
    EXPECT_NEAR(rbs[0].payload[1], 128u, 1u);
    EXPECT_NEAR(rbs[0].payload[2], 224u, 1u);
    EXPECT_EQ(rbs[0].payload[3], 255u);
}

TEST_P(Stage1GpuBackendNativeTest, UnifiedYUpOrientationAndCcwCullingParity)
{
    EXPECT_FALSE(session->GetDevice()->GetCapability().clipSpaceYDown);

    const auto rsParity = OwnRasterShader(kYUpParitySource, "VSMain", "FSMain");
    ASSERT_TRUE(rsParity.IsValid());
    const auto parityRefl = backend->GetShaderReflection(rsParity);
    ASSERT_NE(parityRefl, nullptr);

    const auto pixelOut = OwnBuffer({256u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY});

    constexpr uint64_t kGraphId = 601u;
    FrameGraphData     data;
    data.shaders.push_back({rsParity, parityRefl});

    FrameGraphBuffer fgOut;
    fgOut.buffer  = pixelOut;
    fgOut.usage   = BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC;
    fgOut.size    = 256u;
    fgOut.initial = CopyBufferState::COMMON;
    fgOut.final   = CopyBufferState::COPY_SOURCE;
    data.buffers.push_back(std::move(fgOut));

    FrameGraphImage fgColor;
    fgColor.transient            = true;
    fgColor.initial              = ImageLayout::UNDEFINED;
    fgColor.final                = ImageLayout::GENERAL;
    fgColor.descriptor.imageType = ImageType::IMAGE_2D;
    fgColor.descriptor.format    = PixelFormat::RGBA8_UNORM;
    fgColor.descriptor.extent    = {8u, 8u, 1u};
    fgColor.descriptor.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
    data.images.push_back(std::move(fgColor));

    FrameRasterPass rp;
    rp.color = {kGraphId, 0u};
    rp.load  = LoadOp::CLEAR;
    rp.store = StoreOp::STORE;
    rp.clear = ClearValue(0.f, 0.f, 0.f, 1.f);
    RasterDraw draw;
    draw.shader   = rsParity;
    draw.command  = {6u, 1u, 0u, 0u};
    draw.cullMode = CullModeFlagBits::BACK;
    draw.scissor  = {{0, 0}, {8u, 8u}};
    rp.draws.push_back(std::move(draw));
    data.passes.push_back(std::move(rp));

    BufferImageCopyPass copy;
    copy.buffer             = {kGraphId, 0u};
    copy.image              = {kGraphId, 0u};
    copy.direction          = ImageCopyDirection::IMAGE_TO_BUFFER;
    copy.region.imageExtent = {8u, 8u, 1u};
    copy.region.subRange    = {0u, 0u, 1u, AspectFlagBit::COLOR_BIT};
    data.passes.push_back(std::move(copy));
    data.exports.push_back({{kGraphId, 0u}, 0u, 256u});

    ReadbackRequest rb{};
    rb.requestId = 6001u;
    rb.kind      = ReadbackKind::BUFFER;
    rb.buffer    = pixelOut;
    rb.offset    = 0u;
    rb.size      = 256u;

    const auto comp = RunSingleFrame(std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data)), std::span<const ReadbackRequest>(&rb, 1));
    ASSERT_EQ(comp.status, FrameCompletionStatus::COMPLETE);

    const auto rbs = frameContext->ConsumeReadbacks();
    ASSERT_EQ(rbs.size(), 1u);
    ASSERT_TRUE(rbs[0].succeeded);
    ASSERT_EQ(rbs[0].payload.size(), 256u);
    const auto &pixels = rbs[0].payload;

    // Row 2, col 4 lies inside the +Y upper-half CCW green triangle.
    const size_t topCenter = (2u * 8u + 4u) * 4u;
    EXPECT_EQ(pixels[topCenter + 0u], 0u);
    EXPECT_EQ(pixels[topCenter + 1u], 255u);
    EXPECT_EQ(pixels[topCenter + 2u], 0u);
    EXPECT_EQ(pixels[topCenter + 3u], 255u);

    // Row 6, col 4 lies in the -Y lower half where the CW red triangle must be back-face culled.
    const size_t bottomCenter = (6u * 8u + 4u) * 4u;
    EXPECT_EQ(pixels[bottomCenter + 0u], 0u);
    EXPECT_EQ(pixels[bottomCenter + 1u], 0u);
    EXPECT_EQ(pixels[bottomCenter + 2u], 0u);
    EXPECT_EQ(pixels[bottomCenter + 3u], 255u);
}

TEST_P(Stage1GpuBackendNativeTest, CleanTeardownAndSecondBackendRecreationOnSameDevice)
{
    // Execute work on primary backend, destroy all resources + backend, then recreate a fresh backend on the same DeviceSession.
    const auto src = OwnBuffer({64u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU});
    const auto dst = OwnBuffer({64u, BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY});
    const std::array<uint8_t, 16> pat = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->WriteHostBuffer(src, 0u, std::as_bytes(std::span{pat}))));

    FrameGraphData data;
    FrameGraphBuffer b0;
    b0.buffer      = src;
    b0.usage       = BufferUsageFlagBit::TRANSFER_SRC;
    b0.size        = 64u;
    b0.initial     = CopyBufferState::HOST_WRITE;
    b0.final       = CopyBufferState::HOST_WRITE;
    b0.initialized = true;
    data.buffers.push_back(std::move(b0));

    FrameGraphBuffer b1;
    b1.buffer  = dst;
    b1.usage   = BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC;
    b1.size    = 64u;
    b1.initial = CopyBufferState::COMMON;
    b1.final   = CopyBufferState::COPY_SOURCE;
    data.buffers.push_back(std::move(b1));
    data.passes.push_back(BufferCopyPass{{701u, 0u}, {701u, 1u}, 0u, 0u, 16u});
    data.exports.push_back({{701u, 1u}, 0u, 16u});

    ReadbackRequest rb{};
    rb.requestId = 7001u;
    rb.kind      = ReadbackKind::BUFFER;
    rb.buffer    = dst;
    rb.offset    = 0u;
    rb.size      = 16u;

    const auto comp1 = RunSingleFrame(std::make_shared<const FrozenFrameGraph>(701u, std::move(data)), std::span<const ReadbackRequest>(&rb, 1));
    ASSERT_EQ(comp1.status, FrameCompletionStatus::COMPLETE);
    const auto rbs1 = frameContext->ConsumeReadbacks();
    ASSERT_EQ(rbs1.size(), 1u);
    ASSERT_TRUE(rbs1[0].succeeded);
    EXPECT_EQ(rbs1[0].payload, (std::vector<uint8_t>(pat.begin(), pat.end())));

    // Explicitly destroy handles and tear down first backend before creating a second backend.
    frameContext->WaitIdle();
    frameContext.reset();
    backend->WaitIdle();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->DestroyBuffer(src)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->DestroyBuffer(dst)));
    ownedBuffers.clear();
    backend->WaitIdle();
    backend.reset();

    auto bk2Res = session->GetDevice()->CreateRenderBackend(RenderBackendInit{});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(bk2Res));
    backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(bk2Res));

    auto ctx2Res = backend->CreateFrameContext();
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctx2Res));
    frameContext = std::move(std::get<std::unique_ptr<IFrameContext>>(ctx2Res));

    const auto slot2 = frameContext->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slot2));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(std::get<BackendFrameSlot>(slot2))));
}

static std::vector<NativeBackendMode> GetNativeBackendModes()
{
    std::vector<NativeBackendMode> modes = {
        NativeBackendMode::VULKAN_DYNAMIC_RENDERING,
        NativeBackendMode::VULKAN_RENDERPASS2,
    };
#if defined(SKY_PLATFORM_WINDOWS)
    modes.push_back(NativeBackendMode::DX12);
#endif
#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)
    modes.push_back(NativeBackendMode::METAL);
#endif
    return modes;
}

INSTANTIATE_TEST_SUITE_P(AllNativeBackends,
                         Stage1GpuBackendNativeTest,
                         ::testing::ValuesIn(GetNativeBackendModes()),
                         [](const ::testing::TestParamInfo<NativeBackendMode> &info) { return ModeName(info.param); });
