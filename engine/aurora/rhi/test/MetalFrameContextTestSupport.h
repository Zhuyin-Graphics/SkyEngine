#pragma once

#include "AuroraTestHelper.h"
#include "ShaderArtifactTestHelper.h"

#include <algorithm>
#include <array>
#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/rdg/FrameBindings.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/rhi/Encoder.h>
#include <aurora/rhi/Shader.h>
#include <aurora/rhi/SubmitInfo.h>
#include <bit>
#include <chrono>
#include <core/archive/BinaryData.h>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)
    #include "rdg/MetalFrameCompiler.h"
    #include <MetalDevice.h>
#endif

using namespace sky;
using namespace sky::aurora;
using namespace sky::aurora::test;

#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)
namespace sky::aurora::test {
    inline constexpr uint32_t kSize    = 8;
    inline constexpr uint64_t kGraphId = 1;

    inline std::unique_ptr<IRenderBackend> CreateTestMetalBackend(Device *device, uint32_t inflightFrames = 1)
    {
        RenderBackendInit init{};
        init.inflightFrames = inflightFrames;
        auto created        = device->CreateRenderBackend(init);
        if (!std::holds_alternative<std::unique_ptr<IRenderBackend>>(created))
            return {};
        return std::move(std::get<std::unique_ptr<IRenderBackend>>(created));
    }

    struct ScopedTestMetalFrameContext {
        std::unique_ptr<IFrameContext> ctx;

        ~ScopedTestMetalFrameContext()
        {
            if (ctx) {
                ctx->WaitIdle();
            }
        }

        IFrameContext *operator->() const noexcept
        {
            return ctx.get();
        }

        IFrameContext &operator*() const noexcept
        {
            return *ctx;
        }

        explicit operator bool() const noexcept
        {
            return ctx != nullptr;
        }
    };

    inline ScopedTestMetalFrameContext CreateTestMetalFrameContext(IRenderBackend &backend, uint32_t inflightFrames = 1)
    {
        FrameContextInit init{};
        init.inflightFrames = inflightFrames;
        auto created        = backend.CreateFrameContext(init);
        if (!std::holds_alternative<std::unique_ptr<IFrameContext>>(created))
            return {};
        auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(created));
        if (!ctx)
            return {};
        return ScopedTestMetalFrameContext{std::move(ctx)};
    }

    inline BufferHandle CreateTestBuffer(IRenderBackend &backend, const Buffer::Descriptor &desc)
    {
        BackendBufferDesc bdesc{};
        bdesc.size   = desc.size;
        bdesc.usage  = desc.usage;
        bdesc.memory = desc.memory;
        auto res     = backend.CreateBuffer(bdesc);
        return std::holds_alternative<BufferHandle>(res) ? std::get<BufferHandle>(res) : BufferHandle{};
    }

    inline ImageHandle CreateTestImage(IRenderBackend &backend, const Image::Descriptor &desc)
    {
        BackendImageDesc idesc{};
        idesc.imageType   = desc.imageType;
        idesc.format      = desc.format;
        idesc.extent      = desc.extent;
        idesc.mipLevels   = desc.mipLevels;
        idesc.arrayLayers = desc.arrayLayers;
        idesc.samples     = desc.samples;
        idesc.usage       = desc.usage;
        idesc.viewUsage   = desc.viewUsage;
        idesc.memory      = desc.memory;
        auto res          = backend.CreateImage(idesc);
        return std::holds_alternative<ImageHandle>(res) ? std::get<ImageHandle>(res) : ImageHandle{};
    }

    inline SamplerHandle CreateTestSampler(IRenderBackend &backend, const Sampler::Descriptor &desc = {})
    {
        BackendSamplerDesc sdesc{};
        sdesc.magFilter        = desc.magFilter;
        sdesc.minFilter        = desc.minFilter;
        sdesc.mipmapMode       = desc.mipmapMode;
        sdesc.addressModeU     = desc.addressModeU;
        sdesc.addressModeV     = desc.addressModeV;
        sdesc.addressModeW     = desc.addressModeW;
        sdesc.minLod           = desc.minLod;
        sdesc.maxLod           = desc.maxLod;
        sdesc.maxAnisotropy    = desc.maxAnisotropy;
        sdesc.anisotropyEnable = desc.anisotropyEnable;
        auto res               = backend.CreateSampler(sdesc);
        return std::holds_alternative<SamplerHandle>(res) ? std::get<SamplerHandle>(res) : SamplerHandle{};
    }

    inline void RegisterGraphShader(FrameGraphData &data, IRenderBackend &backend, ShaderHandle shader)
    {
        for (const auto &entry : data.shaders)
            if (entry.handle == shader)
                return;
        data.shaders.push_back({shader, backend.GetShaderReflection(shader)});
    }

    inline void RegisterGraphSampler(FrameGraphData &data, IRenderBackend &backend, SamplerHandle sampler)
    {
        for (const auto &entry : data.samplers)
            if (entry.handle == sampler)
                return;
        if (const auto desc = backend.GetSamplerDesc(sampler))
            data.samplers.push_back({sampler, *desc});
    }

    inline std::shared_ptr<const FrozenFrameGraph>
    BuildClearReadbackGraph(ImageHandle image, const Image::Descriptor &imageDesc, BufferHandle readback,
                            BufferUsageFlags readbackUsage = BufferUsageFlagBit::TRANSFER_DST)
    {
        FrameGraphData data;

        FrameGraphBuffer buffer;
        buffer.buffer  = readback;
        buffer.usage   = readbackUsage;
        buffer.size    = kSize * kSize * 4;
        buffer.initial = CopyBufferState::COMMON;
        buffer.final   = CopyBufferState::HOST_READ;
        data.buffers.push_back(buffer);

        FrameGraphImage target;
        target.image      = image;
        target.descriptor = imageDesc;
        target.initial    = ImageLayout::UNDEFINED;
        target.final      = ImageLayout::TRANSFER_SRC;
        data.images.push_back(target);

        FrameRasterPass clear;
        clear.color = GraphImageHandle{kGraphId, 0};
        clear.load  = LoadOp::CLEAR;
        clear.clear = ClearValue(0.25f, 0.5f, 0.75f, 1.0f);
        data.passes.push_back(clear);

        BufferImageCopyPass copy;
        copy.buffer                 = GraphBufferHandle{kGraphId, 0};
        copy.image                  = GraphImageHandle{kGraphId, 0};
        copy.direction              = ImageCopyDirection::IMAGE_TO_BUFFER;
        copy.region.imageExtent     = {kSize, kSize, 1};
        copy.region.subRange.layers = 1;
        data.passes.push_back(copy);

        data.exports.push_back(GraphBufferExport{GraphBufferHandle{kGraphId, 0}, 0, kSize * kSize * 4});
        return std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data));
    }

    inline ShaderHandle MakeMetalFixtureShader(IRenderBackend &backend, const char *source, ShaderReflection reflection, bool graphics)
    {
        std::vector<ShaderBindingPolicy> policies;
        for (auto &resource : reflection.resources) {
            resource.declarationOwner = "rhi-test/metal-frame-context";
            if (resource.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC || resource.type == ShaderResourceType::STORAGE_BUFFER_DYNAMIC) {
                policies.push_back({resource.set, resource.binding, resource.type});
                resource.type = resource.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC ? ShaderResourceType::UNIFORM_BUFFER
                                                                                            : ShaderResourceType::STORAGE_BUFFER;
            }
        }
        reflection.declarations   = reflection.resources;
        reflection.declaredBlocks = reflection.blocks;
        auto makeArtifact         = [&](ShaderStageFlagBit stage, const char *entry) {
            auto target = reflection;
            std::erase_if(target.resources, [&](const auto &resource) { return !resource.stages.TestBit(stage); });
            for (auto &resource : target.resources)
                resource.stages = stage;
            std::erase_if(target.blocks, [&](const auto &block) {
                return std::none_of(target.resources.begin(), target.resources.end(),
                                    [&](const auto &resource) { return resource.set == block.set && resource.binding == block.binding; });
            });
            std::erase_if(target.nativeBindings, [&](const auto &binding) { return binding.stage != stage; });
            const auto *bytes = reinterpret_cast<const uint8_t *>(source);
            return MakeTestShaderArtifact(ShaderTarget::MSL, stage, {bytes, std::strlen(source)}, entry, std::move(target));
        };
        auto first    = makeArtifact(graphics ? ShaderStageFlagBit::VS : ShaderStageFlagBit::CS, graphics ? "VSMain" : "CSMain");
        auto fragment = graphics ? makeArtifact(ShaderStageFlagBit::FS, "FSMain") : ShaderStageArtifactPtr{};
        if (!first || (graphics && !fragment))
            return {};
        ShaderReflection program;
        std::string      error;
        if (!MergeShaderReflections(first->reflection, program, error) ||
            (fragment && !MergeShaderReflections(fragment->reflection, program, error)))
            return {};
        for (const auto &policy : policies) {
            const auto found = std::find_if(program.resources.begin(), program.resources.end(),
                                            [&](const auto &resource) { return resource.set == policy.set && resource.binding == policy.binding; });
            if (found == program.resources.end())
                return {};
            found->type = policy.type;
        }
        BackendShaderDesc desc{};
        desc.stages.push_back(std::move(first));
        if (fragment)
            desc.stages.push_back(std::move(fragment));
        desc.reflection      = std::move(program);
        desc.bindingPolicies = std::move(policies);
        auto res             = backend.CreateShader(desc);
        return std::holds_alternative<ShaderHandle>(res) ? std::get<ShaderHandle>(res) : ShaderHandle{};
    }

    inline ShaderBlockLayout FixtureUniformBlock(uint32_t set, uint32_t binding, const char *name, bool vector)
    {
        ShaderBlockLayout block;
        block.name       = name;
        block.structName = vector ? "float4" : "Params";
        block.set        = set;
        block.binding    = binding;
        block.size       = vector ? 16 : 4;
        block.alignment  = vector ? 16 : 4;
        ShaderBlockMember member;
        member.name       = vector ? "color" : "value";
        member.size       = block.size;
        member.alignment  = block.alignment;
        member.scalarType = vector ? ShaderScalarType::FLOAT : ShaderScalarType::UINT;
        member.kind       = vector ? ShaderTypeKind::VECTOR : ShaderTypeKind::SCALAR;
        member.cols       = vector ? 4 : 1;
        block.members.push_back(member);
        return block;
    }

    inline ShaderHandle MakeFullscreenShader(IRenderBackend &backend, const char *fragmentSource = nullptr,
                                             const ShaderReflection *reflectionOverride = nullptr)
    {
        const char *source = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct VOut { float4 position [[position]]; };
vertex VOut VSMain(uint vid [[vertex_id]]) {
    const float2 positions[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };
    VOut out;
    out.position = float4(positions[vid], 0.0, 1.0);
    return out;
}
fragment float4 FSMain(VOut in [[stage_in]]) {
    return float4(0.0, 1.0, 0.0, 1.0);
}
)MSL";
        if (fragmentSource != nullptr)
            source = fragmentSource;

        return MakeMetalFixtureShader(backend, source, reflectionOverride ? *reflectionOverride : ShaderReflection{}, true);
    }

    inline bool WaitForCompletion(IFrameContext &ctx, FrameCompletion *outCompletion = nullptr)
    {
        for (uint32_t i = 0; i < 2000; ++i) {
            std::array<FrameCompletion, 1> completion{};
            if (ctx.PollCompleted(completion) != 0) {
                if (outCompletion)
                    *outCompletion = completion[0];
                return completion[0].status == FrameCompletionStatus::COMPLETE;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }

    inline bool SubmitAndReadback(IFrameContext &ctx, std::unique_ptr<RecordedFrame> &recorded, BufferHandle readback, uint64_t size,
                                  std::vector<uint8_t> &outBytes, FrameCompletion *outCompletion = nullptr)
    {
        const ReadbackRequest req{1u, ReadbackKind::BUFFER, readback, {}, 0u, size};
        const auto            submitted = ctx.Submit(recorded, {}, {&req, 1});
        if (!std::holds_alternative<SubmissionAccepted>(submitted))
            return false;
        if (!WaitForCompletion(ctx, outCompletion))
            return false;
        const auto readbacks = ctx.ConsumeReadbacks();
        if (readbacks.size() != 1u || !readbacks[0].succeeded)
            return false;
        outBytes = readbacks[0].payload;
        return outBytes.size() == size;
    }
} // namespace sky::aurora::test


#endif
