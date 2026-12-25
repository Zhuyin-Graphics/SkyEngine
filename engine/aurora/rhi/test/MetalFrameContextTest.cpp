#include "MetalFrameContextTestSupport.h"
#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)

TEST_F(AuroraMetalTest, SamplerRejectsUnavailableAddressModes)
{
    auto *device = GetDevice();
    ASSERT_TRUE(device);
    for (const auto mode : {WrapMode::CLAMP_TO_BORDER, WrapMode::MIRROR_CLAMP_TO_EDGE}) {
        bool supported = false;
        if (mode == WrapMode::CLAMP_TO_BORDER) {
            if (__builtin_available(macOS 10.12, iOS 14.0, *))
                supported = true;
        } else if (__builtin_available(macOS 10.11, iOS 14.0, *))
            supported = true;
        Sampler::Descriptor desc;
        desc.addressModeU = mode;
        SamplerPtr sampler(device->CreateSampler(desc));
        if (!supported)
            EXPECT_FALSE(sampler);
        if (sampler)
            EXPECT_EQ(sampler->GetDevice(), device);
    }
    Sampler::Descriptor invalid;
    invalid.addressModeU = static_cast<WrapMode>(UINT32_MAX);
    SamplerPtr sampler(device->CreateSampler(invalid));
    EXPECT_FALSE(sampler);
}


TEST_F(AuroraMetalTest, QueueRejectsUnknownCommandsWithoutSubmittingFence)
{
    auto *device = GetDevice();
    ASSERT_TRUE(device);
    struct UnknownCommand final : CommandBuffer {
        void Begin() override
        {
        }
        void End() override
        {
        }
        void PipelineBarrier(const BarrierInfo &) override
        {
        }
        std::unique_ptr<GraphicsEncoder> CreateGraphicsEncoder() override
        {
            return {};
        }
        std::unique_ptr<ComputeEncoder> CreateComputeEncoder() override
        {
            return {};
        }
        std::unique_ptr<BlitEncoder> CreateBlitEncoder() override
        {
            return {};
        }
    } unknown;
    auto fence = MakeFence(device, true);
    ASSERT_TRUE(fence);
    EXPECT_EQ(fence->GetDevice(), device);
    ASSERT_TRUE(fence->TryReset().Succeeded());
    SubmitInfo submission;
    submission.commandBuffers = {&unknown};
    submission.fence          = fence.Get();
    auto *queue               = device->GetQueue(QueueType::GRAPHICS);
    EXPECT_EQ(queue->TrySubmit(submission).status, QueueSubmitStatus::REJECTED);
    EXPECT_EQ(fence->Query().status, FenceStatus::PENDING);
    std::unique_ptr<CommandPool> pool(device->CreateCommandPool(QueueType::GRAPHICS));
    ASSERT_TRUE(pool);
    auto *command = pool->Allocate();
    ASSERT_TRUE(command);
    command->Begin();
    command->End();
    submission.commandBuffers = {command, command};
    EXPECT_EQ(queue->TrySubmit(submission).status, QueueSubmitStatus::REJECTED);
    EXPECT_EQ(fence->Query().status, FenceStatus::PENDING);
    submission.commandBuffers = {command};
    EXPECT_TRUE(fence->TryReset().Succeeded());
    ASSERT_EQ(queue->TrySubmit(submission).status, QueueSubmitStatus::ACCEPTED);
    EXPECT_TRUE(fence->WaitFor(2'000'000'000));
    EXPECT_EQ(fence->Query().status, FenceStatus::SIGNALED);
    EXPECT_EQ(queue->TrySubmit(submission).status, QueueSubmitStatus::REJECTED);
}


TEST_F(AuroraMetalTest, RenderBarrierUsesAvailabilityAndRejectsBeforeSubmission)
{
    auto *device = GetDevice();
    ASSERT_TRUE(device);
    Image::Descriptor descriptor;
    descriptor.format = PixelFormat::RGBA8_UNORM;
    descriptor.extent = {kSize, kSize, 1};
    descriptor.usage  = ImageUsageFlagBit::RENDER_TARGET;
    ImagePtr image(device->CreateImage(descriptor));
    ASSERT_TRUE(image);
    auto fence  = MakeFence(device);
    auto signal = MakeTimelineSema(device);
    ASSERT_TRUE(fence && signal);
    std::unique_ptr<CommandPool> pool(device->CreateCommandPool(QueueType::GRAPHICS));
    ASSERT_TRUE(pool);
    auto *command = pool->Allocate();
    ASSERT_TRUE(command);
    BarrierInfo barrier;
    barrier.srcStage = PipelineStageBit::FRAGMENT_SHADER;
    barrier.dstStage = PipelineStageBit::FRAGMENT_SHADER;
    barrier.memoryBarriers.push_back({AccessFlagBit::UAV, AccessFlagBit::SRV});
    SubmitInfo submission;
    submission.commandBuffers   = {command};
    submission.fence            = fence.Get();
    submission.signalSemaphores = {{signal.Get(), 7}};
    bool supported              = false;
    if (__builtin_available(macOS 10.14, iOS 16.0, *))
        supported = true;

    for (const bool deferred : {false, true}) {
        submission.signalSemaphores[0].value = deferred ? 8 : 7;
        ASSERT_TRUE(fence->TryReset().Succeeded());
        command->Begin();
        if (deferred)
            command->PipelineBarrier(barrier);
        {
            auto encoder = command->CreateGraphicsEncoder();
            ASSERT_TRUE(encoder);
            RenderingInfo info;
            info.renderArea        = {{0, 0}, {kSize, kSize}};
            info.numColors         = 1;
            info.colors[0].image   = image.Get();
            info.colors[0].loadOp  = LoadOp::CLEAR;
            info.colors[0].storeOp = StoreOp::STORE;
            encoder->BeginRendering(info);
            if (!deferred) {
                command->PipelineBarrier(barrier);
                command->PipelineBarrier(barrier);
            }
            encoder->EndRendering();
        }
        command->End();
        const auto result = device->GetQueue(QueueType::GRAPHICS)->TrySubmit(submission);
        if (supported) {
            ASSERT_EQ(result.status, QueueSubmitStatus::ACCEPTED);
            EXPECT_TRUE(fence->WaitFor(2'000'000'000));
            EXPECT_EQ(signal->GetCurrentValue(), submission.signalSemaphores[0].value);
        } else {
            EXPECT_EQ(result.status, QueueSubmitStatus::REJECTED);
            EXPECT_EQ(result.error.code, GpuErrorCode::UNSUPPORTED);
            EXPECT_EQ(fence->Query().status, FenceStatus::PENDING);
            EXPECT_EQ(signal->GetCurrentValue(), 0);
        }
    }
    command->Begin();
    command->End();
    submission.signalSemaphores[0].value = 9;
    ASSERT_TRUE(fence->TryReset().Succeeded());
    ASSERT_EQ(device->GetQueue(QueueType::GRAPHICS)->TrySubmit(submission).status, QueueSubmitStatus::ACCEPTED);
    EXPECT_TRUE(fence->WaitFor(2'000'000'000));
    EXPECT_EQ(signal->GetCurrentValue(), 9);
}


TEST_F(AuroraMetalTest, QueueWaitPrecedesAlreadyRecordedCopy)
{
    auto *device = GetDevice();
    ASSERT_TRUE(device);
    Buffer::Descriptor desc;
    desc.size   = 16;
    desc.memory = MemoryType::CPU_TO_GPU;
    desc.usage  = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST;
    BufferPtr source(device->CreateBuffer(desc)), target(device->CreateBuffer(desc));
    ASSERT_TRUE(source && target);
    auto *sourceBytes = source->Map();
    auto *targetBytes = target->Map();
    ASSERT_TRUE(sourceBytes && targetBytes);
    std::memset(sourceBytes, 0x5a, 16);
    std::memset(targetBytes, 0, 16);
    source->UnMap();
    target->UnMap();
    auto gate  = MakeTimelineSema(device);
    auto fence = MakeFence(device);
    ASSERT_TRUE(gate && fence);
    EXPECT_EQ(gate->GetDevice(), device);
    std::unique_ptr<CommandPool> pool(device->CreateCommandPool(QueueType::GRAPHICS));
    ASSERT_TRUE(pool);
    auto *command = pool->Allocate();
    ASSERT_TRUE(command);
    command->Begin();
    {
        auto copy = command->CreateBlitEncoder();
        copy->CopyBuffer(source.Get(), target.Get(), 16, 0, 0);
    }
    command->End();
    SubmitInfo submission;
    submission.commandBuffers = {command};
    submission.waitSemaphores = {{gate.Get(), 1, PipelineStageBit::TRANSFER}};
    submission.fence          = fence.Get();
    const auto submitted      = device->GetQueue(QueueType::GRAPHICS)->TrySubmit(submission);
    // Release the gate even after a failed check so test teardown cannot strand GPU work.
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const auto              beforeSignal = fence->Query();
    std::array<uint8_t, 16> before{};
    std::memcpy(before.data(), targetBytes, 16);
    gate->Signal(1);
    ASSERT_EQ(submitted.status, QueueSubmitStatus::ACCEPTED);
    EXPECT_EQ(beforeSignal.status, FenceStatus::PENDING);
    EXPECT_EQ(before, (std::array<uint8_t, 16>{}));
    ASSERT_TRUE(fence->WaitFor(2'000'000'000));
    for (uint32_t i = 0; i < 16; ++i)
        EXPECT_EQ(targetBytes[i], 0x5a);
}


TEST_F(AuroraMetalTest, FenceCannotBeRearmedAcrossQueuesWhileSubmitted)
{
    auto *device = GetDevice();
    ASSERT_TRUE(device);
    auto gate  = MakeTimelineSema(device);
    auto fence = MakeFence(device);
    ASSERT_TRUE(gate && fence);
    SubmitInfo first;
    first.waitSemaphores = {{gate.Get(), 1, PipelineStageBit::TOP}};
    first.fence          = fence.Get();
    const auto submitted = device->GetQueue(QueueType::GRAPHICS)->TrySubmit(first);
    SubmitInfo second;
    second.fence      = fence.Get();
    const auto reused = device->GetQueue(QueueType::TRANSFER)->TrySubmit(second);
    const auto reset  = fence->TryReset();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const auto beforeSignal = fence->Query();
    gate->Signal(1);
    ASSERT_EQ(submitted.status, QueueSubmitStatus::ACCEPTED);
    EXPECT_EQ(reused.status, QueueSubmitStatus::REJECTED);
    EXPECT_FALSE(reset.Succeeded());
    EXPECT_EQ(beforeSignal.status, FenceStatus::PENDING);
    ASSERT_TRUE(fence->WaitFor(2'000'000'000));
    ASSERT_EQ(device->GetQueue(QueueType::TRANSFER)->TrySubmit(second).status, QueueSubmitStatus::ACCEPTED);
    EXPECT_TRUE(fence->WaitFor(2'000'000'000));
}


TEST_F(AuroraMetalTest, FrameContextClearAndReadback)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
    auto backend = CreateTestMetalBackend(device, 1);
    ASSERT_NE(backend, nullptr);

    Image::Descriptor imageDesc;
    imageDesc.format      = PixelFormat::RGBA8_UNORM;
    imageDesc.extent      = {kSize, kSize, 1};
    imageDesc.mipLevels   = 1;
    imageDesc.arrayLayers = 1;
    imageDesc.samples     = SampleCount::X1;
    imageDesc.usage       = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
    imageDesc.memory      = MemoryType::GPU_ONLY;
    const auto image      = CreateTestImage(*backend, imageDesc);
    ASSERT_TRUE(image.IsValid());

    Buffer::Descriptor bufferDesc;
    bufferDesc.size     = kSize * kSize * 4;
    bufferDesc.usage    = BufferUsageFlagBit::TRANSFER_DST;
    bufferDesc.memory   = MemoryType::CPU_TO_GPU;
    const auto readback = CreateTestBuffer(*backend, bufferDesc);
    ASSERT_TRUE(readback.IsValid());

    auto graph = BuildClearReadbackGraph(image, imageDesc, readback);
    auto begun = backend->BeginFrameSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
    const auto slot = std::get<BackendFrameSlot>(begun);

    auto compiled = backend->CompileFrame(slot, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto plan = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));

    auto dispatched = backend->DispatchEncode(plan);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    const auto ticket = std::get<EncodingTicket>(dispatched);

    auto collected = backend->TryCollectEncode(ticket);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));

    std::vector<uint8_t> pixels;
    ASSERT_TRUE(SubmitAndReadback(*backend, recorded, readback, bufferDesc.size, pixels));
    for (uint32_t i = 0; i < kSize * kSize; ++i) {
        EXPECT_NE(pixels[i * 4 + 0], 0);
        EXPECT_NE(pixels[i * 4 + 1], 0);
        EXPECT_NE(pixels[i * 4 + 2], 0);
        EXPECT_EQ(pixels[i * 4 + 3], 255);
    }
}


TEST_F(AuroraMetalTest, RasterDynamicUniformOffsetsRemainDistinctAcrossDraws)
{
    auto *device = GetDevice();
    ASSERT_TRUE(device);
    auto backend = CreateTestMetalBackend(device, 1);
    ASSERT_TRUE(backend);
    const uint32_t     stride = std::max(256u, device->GetCapability().minUniformBufferOffsetAlignment);
    Buffer::Descriptor uniformDesc;
    uniformDesc.size    = uint64_t(stride) * 4;
    uniformDesc.usage   = BufferUsageFlagBit::UNIFORM;
    uniformDesc.memory  = MemoryType::CPU_TO_GPU;
    const auto uniform  = CreateTestBuffer(*backend, uniformDesc);
    ASSERT_TRUE(uniform.IsValid());
    std::vector<std::byte> uniformBytes(static_cast<size_t>(uniformDesc.size), std::byte{0});
    const std::array<float, 4> values[] = {{.2f, 0, 0, 0}, {0, .8f, 0, 0}, {.6f, .3f, 0, 0}};
    for (uint32_t i = 0; i < 3; ++i)
        std::memcpy(uniformBytes.data() + uint64_t(i + 1) * stride, values[i].data(), sizeof(values[i]));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->WriteHostBuffer(uniform, 0, uniformBytes)));
    ShaderReflection reflection;
    for (const uint32_t binding : {3u, 1u}) {
        ShaderResource resource;
        resource.type    = ShaderResourceType::UNIFORM_BUFFER_DYNAMIC;
        resource.name    = binding == 3 ? "a" : "b";
        resource.set     = 1;
        resource.binding = binding;
        resource.stages  = binding == 3 ? ShaderStageFlagBit::VS | ShaderStageFlagBit::FS : ShaderStageFlags(ShaderStageFlagBit::FS);
        reflection.resources.push_back(resource);
        reflection.blocks.push_back(FixtureUniformBlock(1, binding, resource.name.c_str(), true));
    }
    reflection.nativeBindings = {{1, 3, ShaderStageFlagBit::VS, 2, ShaderNativeCategory::METAL_BUFFER},
                                 {1, 3, ShaderStageFlagBit::FS, 5, ShaderNativeCategory::METAL_BUFFER},
                                 {1, 1, ShaderStageFlagBit::FS, 9, ShaderNativeCategory::METAL_BUFFER}};
    const auto shader         = MakeFullscreenShader(*backend, R"MSL(
#include <metal_stdlib>
using namespace metal;
struct VOut { float4 position [[position]]; float red; };
vertex VOut VSMain(uint id [[vertex_id]], constant float4 &a [[buffer(2)]]) {
    const float2 positions[3] = {float2(-1, -1), float2(3, -1), float2(-1, 3)};
    VOut result; result.position = float4(positions[id], 0, 1); result.red = a.r; return result;
}
fragment float4 FSMain(VOut input [[stage_in]], constant float4 &a [[buffer(5)]], constant float4 &b [[buffer(9)]]) {
    return float4(input.red, b.g, a.r, 1);
}
)MSL",
                                                     &reflection);
    ASSERT_TRUE(shader.IsValid());
    const auto shaderRefl = backend->GetShaderReflection(shader);
    ASSERT_TRUE(shaderRefl);
    Image::Descriptor imageDesc;
    imageDesc.format = PixelFormat::RGBA8_UNORM;
    imageDesc.extent = {kSize, kSize, 1};
    imageDesc.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
    const auto image = CreateTestImage(*backend, imageDesc);
    ASSERT_TRUE(image.IsValid());
    Buffer::Descriptor readbackDesc;
    readbackDesc.size   = kSize * kSize * 4;
    readbackDesc.usage  = BufferUsageFlagBit::TRANSFER_DST;
    readbackDesc.memory = MemoryType::GPU_TO_CPU;
    const auto readback = CreateTestBuffer(*backend, readbackDesc);
    ASSERT_TRUE(readback.IsValid());
    auto data = BuildClearReadbackGraph(image, imageDesc, readback)->GetData();
    RegisterGraphShader(data, *backend, shader);
    FrameGraphBuffer constants;
    constants.buffer      = uniform;
    constants.usage       = uniformDesc.usage;
    constants.size        = uniformDesc.size;
    constants.initial     = CopyBufferState::HOST_WRITE;
    constants.final       = CopyBufferState::SHADER_READ;
    constants.initialized = true;
    data.buffers.push_back(constants);
    FrameRasterPass pass;
    pass.color = {kGraphId, 0};
    pass.load  = LoadOp::LOAD;
    for (uint32_t i = 0; i < 2; ++i) {
        RasterDraw draw;
        draw.shader              = shader;
        draw.command.vertexCount = 3;
        draw.scissor             = {{static_cast<int32_t>(i * 4), 0}, {4, kSize}};
        RasterBindingDraft bindings;
        bindings.uniforms.push_back({1, 3, {{kGraphId, 1}, 0, 16}, (i ? 3u : 1u) * stride});
        bindings.uniforms.push_back({1, 1, {{kGraphId, 1}, 0, 16}, (i ? 3u : 2u) * stride});
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, *shaderRefl, std::move(bindings))));
        pass.draws.push_back(std::move(draw));
    }
    data.passes.insert(data.passes.begin() + 1, std::move(pass));
    auto       graph = std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data));
    const auto begun = backend->BeginFrameSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
    auto compiled = backend->CompileFrame(std::get<BackendFrameSlot>(begun), graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto       plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    const auto dispatched = backend->DispatchEncode(plan);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto collected = backend->TryCollectEncode(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto                 recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    std::vector<uint8_t> pixels;
    ASSERT_TRUE(SubmitAndReadback(*backend, recorded, readback, readbackDesc.size, pixels));
    const std::array<int, 3> expected[] = {{51, 204, 51}, {153, 77, 153}};
    for (uint32_t i = 0; i < 2; ++i)
        for (uint32_t channel = 0; channel < 3; ++channel)
            EXPECT_NEAR(pixels[(4 * kSize + 2 + i * 4) * 4 + channel], expected[i][channel], 2);
}


TEST_F(AuroraMetalTest, FrameContextDrawsFullscreenTriangle)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
    auto backend = CreateTestMetalBackend(device, 1);
    ASSERT_NE(backend, nullptr);

    Image::Descriptor imageDesc;
    imageDesc.format      = PixelFormat::RGBA8_UNORM;
    imageDesc.extent      = {kSize, kSize, 1};
    imageDesc.mipLevels   = 1;
    imageDesc.arrayLayers = 1;
    imageDesc.samples     = SampleCount::X1;
    imageDesc.usage       = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
    imageDesc.memory      = MemoryType::GPU_ONLY;
    const auto image      = CreateTestImage(*backend, imageDesc);
    ASSERT_TRUE(image.IsValid());

    Buffer::Descriptor bufferDesc;
    bufferDesc.size     = kSize * kSize * 4;
    bufferDesc.usage    = BufferUsageFlagBit::TRANSFER_DST;
    bufferDesc.memory   = MemoryType::CPU_TO_GPU;
    const auto readback = CreateTestBuffer(*backend, bufferDesc);
    ASSERT_TRUE(readback.IsValid());

    const auto shader = MakeFullscreenShader(*backend);
    ASSERT_TRUE(shader.IsValid());

    FrameGraphData   data;
    RegisterGraphShader(data, *backend, shader);
    FrameGraphBuffer buffer;
    buffer.buffer  = readback;
    buffer.usage   = bufferDesc.usage;
    buffer.size    = bufferDesc.size;
    buffer.initial = CopyBufferState::COMMON;
    buffer.final   = CopyBufferState::HOST_READ;
    data.buffers.push_back(buffer);

    FrameGraphImage target;
    target.image      = image;
    target.descriptor = imageDesc;
    target.initial    = ImageLayout::UNDEFINED;
    target.final      = ImageLayout::TRANSFER_SRC;
    data.images.push_back(target);

    FrameRasterPass raster;
    raster.color = GraphImageHandle{kGraphId, 0};
    raster.load  = LoadOp::CLEAR;
    raster.clear = ClearValue(0.25f, 0.5f, 0.75f, 1.0f);
    raster.draws.push_back({shader, {}, {3, 1, 0, 0}, {}});
    data.passes.push_back(raster);

    BufferImageCopyPass copy;
    copy.buffer                 = GraphBufferHandle{kGraphId, 0};
    copy.image                  = GraphImageHandle{kGraphId, 0};
    copy.direction              = ImageCopyDirection::IMAGE_TO_BUFFER;
    copy.region.imageExtent     = {kSize, kSize, 1};
    copy.region.subRange.layers = 1;
    data.passes.push_back(copy);
    data.exports.push_back(GraphBufferExport{GraphBufferHandle{kGraphId, 0}, 0, bufferDesc.size});

    auto graph = std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data));
    auto begun = backend->BeginFrameSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));

    auto compiled = backend->CompileFrame(std::get<BackendFrameSlot>(begun), graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto plan = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));

    auto dispatched = backend->DispatchEncode(plan);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto collected = backend->TryCollectEncode(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto                 recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    std::vector<uint8_t> pixels;
    ASSERT_TRUE(SubmitAndReadback(*backend, recorded, readback, bufferDesc.size, pixels));
    for (uint32_t i = 0; i < kSize * kSize; ++i) {
        EXPECT_EQ(pixels[i * 4 + 0], 0);
        EXPECT_EQ(pixels[i * 4 + 1], 255);
        EXPECT_EQ(pixels[i * 4 + 2], 0);
        EXPECT_EQ(pixels[i * 4 + 3], 255);
    }
}

namespace {
    ShaderStageArtifactPtr MetalConstantArtifact(const char *source, ShaderStageFlagBit stage, std::vector<ShaderVariantBinding> bindings = {})
    {
        const auto *bytes = reinterpret_cast<const uint8_t *>(source);
        const auto  base  = MakeTestShaderArtifact(ShaderTarget::MSL, stage, {bytes, std::strlen(source)},
                                                   stage == ShaderStageFlagBit::VS ? "VSMain" : "FSMain");
        if (!base)
            return {};
        auto artifact = *base;
        if (bindings.empty()) {
            if (stage == ShaderStageFlagBit::VS)
                bindings = {{"FLIP", "flip", ShaderVariantType::BOOL, ShaderVariantLowering::NATIVE, 1, 0}};
            else
                bindings = {{"SIGNED", "signedValue", ShaderVariantType::INT32, ShaderVariantLowering::NATIVE, 0, 1},
                            {"ENABLED", "enabled", ShaderVariantType::BOOL, ShaderVariantLowering::NATIVE, 1, 0},
                            {"UNSIGNED", "unsignedValue", ShaderVariantType::UINT32, ShaderVariantLowering::NATIVE, 2, 2},
                            {"MULTIPLIER", "multiplier", ShaderVariantType::UINT32, ShaderVariantLowering::NATIVE, 3, 5}};
        }
        artifact.variantBindings = std::move(bindings);
        std::string error;
        if (!SealShaderArtifact(artifact, error))
            return {};
        return std::make_shared<const ShaderStageArtifact>(std::move(artifact));
    }
    ShaderHandle MetalConstantProgram(IRenderBackend               &backend,
                                      const ShaderStageArtifactPtr &vertex,
                                      const ShaderStageArtifactPtr &fragment,
                                      const ShaderSpecialization   *values = nullptr)
    {
        if (!vertex || !fragment)
            return {};
        ShaderReflection reflection;
        std::string      error;
        if (!MergeShaderReflections(vertex->reflection, reflection, error) || !MergeShaderReflections(fragment->reflection, reflection, error))
            return {};
        BackendShaderDesc desc{};
        desc.stages     = {vertex, fragment};
        desc.reflection = std::move(reflection);
        if (values)
            desc.specialization = *values;
        auto res = backend.CreateShader(desc);
        return std::holds_alternative<ShaderHandle>(res) ? std::get<ShaderHandle>(res) : ShaderHandle{};
    }
    constexpr const char *MetalConstantVertex   = R"MSL(
        #include <metal_stdlib>
        using namespace metal;
        constant bool flip [[function_constant(1)]];
        struct Vertex { float4 position [[position]]; };
        vertex Vertex VSMain(uint id [[vertex_id]]) {
            const float2 positions[3] = {float2(-1,-1), float2(3,-1), float2(-1,3)};
            Vertex v;
            v.position = float4(positions[id], 0, 1);
            if (is_function_constant_defined(flip) && flip)
                v.position.y = -v.position.y;
            return v;
        }
    )MSL";
    constexpr const char *MetalConstantFragment = R"MSL(
        #include <metal_stdlib>
        using namespace metal;
        constant int signedValue [[function_constant(0)]];
        constant bool enabled [[function_constant(1)]];
        constant uint unsignedValue [[function_constant(2)]];
        constant uint multiplier [[function_constant(3)]];
        fragment float4 FSMain() {
            const int i = is_function_constant_defined(signedValue) ? signedValue : 1;
            const bool b = is_function_constant_defined(enabled) ? enabled : false;
            const uint u = is_function_constant_defined(unsignedValue) ? unsignedValue : 2;
            const float f = is_function_constant_defined(multiplier) ? float(multiplier) * 0.1f : 0.5f;
            return float4(float(i) * 0.1f, b ? 0.8f : 0.2f, float(u) * f * 0.1f, 1);
        }
    )MSL";
} // namespace


TEST_F(AuroraMetalTest, SpecializationValuesProducePrivateFunctionsAndPreserveSharedDefaults)
{
    auto *device = GetDevice();
    ASSERT_TRUE(device);
    auto backend = CreateTestMetalBackend(device, 1);
    ASSERT_TRUE(backend);
    const auto vertex   = MetalConstantArtifact(MetalConstantVertex, ShaderStageFlagBit::VS);
    const auto fragment = MetalConstantArtifact(MetalConstantFragment, ShaderStageFlagBit::FS);
    ASSERT_TRUE(vertex && fragment);
    ShaderSpecialization first, second;
    first.entries = {{0, 3, ShaderStageFlagBit::FS, ShaderVariantType::INT32, "SIGNED"},
                     {1, 1, ShaderStageFlagBit::FS, ShaderVariantType::BOOL, "ENABLED"},
                     {2, 4, ShaderStageFlagBit::FS, ShaderVariantType::UINT32, "UNSIGNED"},
                     {3, 5, ShaderStageFlagBit::FS, ShaderVariantType::UINT32, "MULTIPLIER"}};
    second.entries = {{0, 7, ShaderStageFlagBit::FS, ShaderVariantType::INT32, "SIGNED"},
                      {1, 0, ShaderStageFlagBit::FS, ShaderVariantType::BOOL, "ENABLED"},
                      {2, 2, ShaderStageFlagBit::FS, ShaderVariantType::UINT32, "UNSIGNED"},
                      {3, 10, ShaderStageFlagBit::FS, ShaderVariantType::UINT32, "MULTIPLIER"}};
    const std::array shaders{MetalConstantProgram(*backend, vertex, fragment), MetalConstantProgram(*backend, vertex, fragment, &first),
                             MetalConstantProgram(*backend, vertex, fragment, &second), MetalConstantProgram(*backend, vertex, fragment)};
    for (const auto &shader : shaders)
        ASSERT_TRUE(shader.IsValid());
    Image::Descriptor imageDesc;
    imageDesc.format = PixelFormat::RGBA8_UNORM;
    imageDesc.extent = {kSize * 4, kSize, 1};
    imageDesc.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
    const auto image = CreateTestImage(*backend, imageDesc);
    ASSERT_TRUE(image.IsValid());
    Buffer::Descriptor bufferDesc;
    bufferDesc.size     = uint64_t(imageDesc.extent.width) * imageDesc.extent.height * 4;
    bufferDesc.usage    = BufferUsageFlagBit::TRANSFER_DST;
    bufferDesc.memory   = MemoryType::CPU_TO_GPU;
    const auto readback = CreateTestBuffer(*backend, bufferDesc);
    ASSERT_TRUE(readback.IsValid());
    FrameGraphData data;
    for (const auto &shader : shaders)
        RegisterGraphShader(data, *backend, shader);
    data.buffers.push_back({readback, bufferDesc.usage, bufferDesc.size, CopyBufferState::COMMON, CopyBufferState::HOST_READ, false});
    FrameGraphImage target;
    target.image      = image;
    target.descriptor = imageDesc;
    target.initial    = ImageLayout::UNDEFINED;
    target.final      = ImageLayout::TRANSFER_SRC;
    data.images.push_back(target);
    FrameRasterPass pass;
    pass.color = {kGraphId, 0};
    for (uint32_t index = 0; index < shaders.size(); ++index) {
        RasterDraw draw;
        draw.shader              = shaders[index];
        draw.command.vertexCount = 3;
        draw.scissor             = {{static_cast<int32_t>(index * kSize), 0}, {kSize, kSize}};
        pass.draws.push_back(std::move(draw));
    }
    data.passes.emplace_back(std::move(pass));
    BufferImageCopyPass copy;
    copy.buffer                 = {kGraphId, 0};
    copy.image                  = {kGraphId, 0};
    copy.direction              = ImageCopyDirection::IMAGE_TO_BUFFER;
    copy.region.imageExtent     = imageDesc.extent;
    copy.region.subRange.layers = 1;
    data.passes.emplace_back(copy);
    data.exports.push_back({{kGraphId, 0}, 0, bufferDesc.size});
    const auto graph = std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data));
    const auto begun = backend->BeginFrameSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
    auto compiled = backend->CompileFrame(std::get<BackendFrameSlot>(begun), graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto       plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    const auto dispatched = backend->DispatchEncode(plan);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto collected = backend->TryCollectEncode(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto                 recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    std::vector<uint8_t> pixels;
    ASSERT_TRUE(SubmitAndReadback(*backend, recorded, readback, bufferDesc.size, pixels));
    const std::array colors{std::array{25.5f, 51.f, 25.5f}, std::array{76.5f, 204.f, 51.f}, std::array{178.5f, 51.f, 51.f},
                            std::array{25.5f, 51.f, 25.5f}};
    for (uint32_t index = 0; index < colors.size(); ++index) {
        const auto offset = (kSize / 2 * imageDesc.extent.width + index * kSize + kSize / 2) * 4;
        for (uint32_t channel = 0; channel < 3; ++channel)
            EXPECT_NEAR(pixels[offset + channel], colors[index][channel], 1) << "shader " << index << " channel " << channel;
        EXPECT_EQ(pixels[offset + 3], 255u);
    }
}


TEST_F(AuroraMetalTest, SpecializationRejectsInvalidValuesAndAllowsIndependentStageTypes)
{
    auto *device = GetDevice();
    ASSERT_TRUE(device);
    auto backend = CreateTestMetalBackend(device, 1);
    ASSERT_TRUE(backend);
    const auto vertex   = MetalConstantArtifact(MetalConstantVertex, ShaderStageFlagBit::VS);
    const auto fragment = MetalConstantArtifact(MetalConstantFragment, ShaderStageFlagBit::FS);
    ASSERT_TRUE(vertex && fragment);
    for (const auto &entries : {std::vector<ShaderSpecializationEntry>{{99, 1}},
                                std::vector<ShaderSpecializationEntry>{{0, 1, ShaderStageFlagBit::FS, ShaderVariantType::INT32, "SIGNED"},
                                                                       {0, 2, ShaderStageFlagBit::FS, ShaderVariantType::INT32, "SIGNED"}},
                                std::vector<ShaderSpecializationEntry>{{1, 2, ShaderStageFlagBit::FS, ShaderVariantType::BOOL, "ENABLED"}}}) {
        const ShaderSpecialization values{entries};
        EXPECT_FALSE(MetalConstantProgram(*backend, vertex, fragment, &values).IsValid());
    }
    const auto conflicting = MetalConstantArtifact(R"MSL(
        #include <metal_stdlib>
        using namespace metal;
        constant uint enabled [[function_constant(1)]];
        fragment float4 FSMain() {
            const uint value = is_function_constant_defined(enabled) ? enabled : 1;
            return float4(float(value), 0, 0, 1);
        }
    )MSL",
                                                   ShaderStageFlagBit::FS, {{"ENABLED", "enabled", ShaderVariantType::UINT32, ShaderVariantLowering::NATIVE, 1, 1}});
    ASSERT_TRUE(conflicting);
    const ShaderSpecialization conflict{{{1, 1, ShaderStageFlagBit::VS, ShaderVariantType::BOOL, "FLIP"},
                                         {1, 2, ShaderStageFlagBit::FS, ShaderVariantType::UINT32, "ENABLED"}}};
    EXPECT_TRUE(MetalConstantProgram(*backend, vertex, conflicting, &conflict).IsValid());
    const auto unsupported = MetalConstantArtifact(R"MSL(
        #include <metal_stdlib>
        using namespace metal;
        constant half halfValue [[function_constant(8)]];
        fragment float4 FSMain() {
            const half value = is_function_constant_defined(halfValue) ? halfValue : half(1);
            return float4(float(value), 0, 0, 1);
        }
    )MSL",
                                                   ShaderStageFlagBit::FS,
                                                   {{"HALF", "halfValue", ShaderVariantType::UINT32, ShaderVariantLowering::NATIVE, 8, 1}});
    ASSERT_TRUE(unsupported);
    const ShaderSpecialization halfValue{{{8, 1, ShaderStageFlagBit::FS, ShaderVariantType::UINT32, "HALF"}}};
    EXPECT_FALSE(MetalConstantProgram(*backend, vertex, unsupported, &halfValue).IsValid());
}


TEST_F(AuroraMetalTest, GraphicsPipelinesReuseAcrossFramesAndRemainPinnedAfterCacheClear)
{
    auto *device = static_cast<MetalDevice *>(GetDevice());
    ASSERT_TRUE(device);
    auto backend = CreateTestMetalBackend(device, 1);
    ASSERT_TRUE(backend);
    const auto shader = MakeFullscreenShader(*backend);
    ASSERT_TRUE(shader.IsValid());
    Image::Descriptor descriptor;
    descriptor.format = PixelFormat::RGBA8_UNORM;
    descriptor.extent = {kSize, kSize, 1};
    descriptor.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
    const auto image    = CreateTestImage(*backend, descriptor);
    const auto readback = CreateTestBuffer(*backend, {kSize * kSize * 4, BufferUsageFlagBit::TRANSFER_DST, MemoryType::CPU_TO_GPU});
    ASSERT_TRUE(image.IsValid() && readback.IsValid());
    auto data = BuildClearReadbackGraph(image, descriptor, readback)->GetData();
    RegisterGraphShader(data, *backend, shader);
    RasterDraw draw;
    draw.shader              = shader;
    draw.command.vertexCount = 3;
    std::get<FrameRasterPass>(data.passes[0]).draws.push_back(draw);
    const auto                   graph = std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data));
    CounterPtr<GraphicsPipeline> previous;
    std::vector<uint8_t>         pixels;
    for (uint32_t round = 0; round < 3; ++round) {
        const auto begun = backend->BeginFrameSlot();
        ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
        auto compiled = backend->CompileFrame(std::get<BackendFrameSlot>(begun), graph);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto        plan     = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
        const auto &native   = static_cast<const MetalCompiledFrame &>(*plan);
        const auto &pipeline = std::get<MetalRasterStep>(native.encoder->steps[0]).draws[0].pipeline;
        if (round == 1) {
            EXPECT_EQ(pipeline.Get(), previous.Get());
            device->GetFramePipelineCache().Clear();
            previous.Reset(nullptr);
            EXPECT_EQ(pipeline->GetRef(), 1u);
        } else if (!round) {
            previous = pipeline;
        }
        const auto dispatched = backend->DispatchEncode(plan);
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
        auto collected = backend->TryCollectEncode(std::get<EncodingTicket>(dispatched));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
        auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
        ASSERT_TRUE(SubmitAndReadback(*backend, recorded, readback, kSize * kSize * 4, pixels));
    }
    EXPECT_EQ(pixels[(4 * kSize + 4) * 4 + 1], 255u);
}


TEST_F(AuroraMetalTest, FrameContextDirectAndIndirectComputeUseDynamicOffsetsInBindingOrder)
{
    auto *device = static_cast<MetalDevice *>(GetDevice());
    ASSERT_TRUE(device);
    for (const bool indirect : {false, true}) {
        SCOPED_TRACE(indirect ? "indirect" : "direct");
        auto backend = CreateTestMetalBackend(device, 1);
        ASSERT_TRUE(backend);
        const char      *source = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct Params { uint value; };
kernel void CSMain(constant Params &first [[buffer(0)]], constant Params &second [[buffer(1)]],
                   device uint *output [[buffer(2)]], uint id [[thread_position_in_grid]]) {
    output[id] = first.value + 10 * second.value + id;
}
)MSL";
        ShaderReflection reflection;
        for (const auto binding : {1u, 3u}) {
            ShaderResource uniform;
            uniform.type    = ShaderResourceType::UNIFORM_BUFFER_DYNAMIC;
            uniform.name    = binding == 1 ? "first" : "second";
            uniform.binding = binding;
            uniform.stages  = ShaderStageFlagBit::CS;
            reflection.resources.push_back(uniform);
            reflection.blocks.push_back(FixtureUniformBlock(0, binding, uniform.name.c_str(), false));
            reflection.nativeBindings.push_back({0, binding, ShaderStageFlagBit::CS, binding == 1 ? 0u : 1u, ShaderNativeCategory::METAL_BUFFER});
        }
        ShaderResource storage;
        storage.name          = "output";
        storage.type          = ShaderResourceType::STORAGE_BUFFER;
        storage.set           = 1;
        storage.access        = ShaderResourceAccess::READ_WRITE;
        storage.bufferKind    = ShaderBufferKind::STRUCTURED;
        storage.elementStride = 4;
        storage.stages        = ShaderStageFlagBit::CS;
        reflection.resources.push_back(storage);
        reflection.nativeBindings.push_back({1, 0, ShaderStageFlagBit::CS, 2, ShaderNativeCategory::METAL_BUFFER});
        reflection.threadGroupSize[0] = reflection.threadGroupSize[1] = reflection.threadGroupSize[2] = 1;
        const auto shader = MakeMetalFixtureShader(*backend, source, reflection, false);
        ASSERT_TRUE(shader.IsValid());
        Buffer::Descriptor bufferDesc;
        bufferDesc.size   = 1024;
        bufferDesc.usage  = BufferUsageFlagBit::UNIFORM;
        bufferDesc.memory = MemoryType::CPU_TO_GPU;
        const auto input  = CreateTestBuffer(*backend, bufferDesc);
        ASSERT_TRUE(input.IsValid());
        std::array<uint32_t, 256> values{};
        values[64]  = 11;
        values[128] = 7;
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
            backend->WriteHostBuffer(input, 0, std::as_bytes(std::span<const uint32_t>(values)))));
        bufferDesc.size   = 16;
        bufferDesc.usage  = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_SRC;
        bufferDesc.memory = MemoryType::GPU_ONLY;
        const auto output = CreateTestBuffer(*backend, bufferDesc);
        ASSERT_TRUE(output.IsValid());
        bufferDesc.usage    = BufferUsageFlagBit::TRANSFER_DST;
        bufferDesc.memory   = MemoryType::CPU_TO_GPU;
        const auto readback = CreateTestBuffer(*backend, bufferDesc);
        ASSERT_TRUE(readback.IsValid());
        FrameGraphData data;
        RegisterGraphShader(data, *backend, shader);
        data.buffers.push_back({input, BufferUsageFlagBit::UNIFORM, 1024, CopyBufferState::HOST_WRITE, CopyBufferState::HOST_WRITE, true});
        data.buffers.push_back({output, BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_SRC, 16, CopyBufferState::COMMON,
                                CopyBufferState::COMMON, false});
        data.buffers.push_back({readback, BufferUsageFlagBit::TRANSFER_DST, 16, CopyBufferState::COMMON, CopyBufferState::HOST_READ, false});
        FrameComputePass compute;
        compute.shader   = shader;
        compute.dispatch = CmdDispatch{4, 1, 1};
        if (indirect) {
            const CmdDispatch  dispatch{4, 1, 1};
            Buffer::Descriptor argumentDesc;
            argumentDesc.size   = sizeof(dispatch);
            argumentDesc.usage  = BufferUsageFlagBit::TRANSFER_SRC;
            argumentDesc.memory = MemoryType::CPU_TO_GPU;
            const auto upload   = CreateTestBuffer(*backend, argumentDesc);
            ASSERT_TRUE(upload.IsValid());
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
                backend->WriteHostBuffer(upload, 0, std::as_bytes(std::span<const CmdDispatch>(&dispatch, 1)))));
            argumentDesc.usage        = BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::INDIRECT;
            argumentDesc.memory       = MemoryType::GPU_ONLY;
            const auto argumentBuffer = CreateTestBuffer(*backend, argumentDesc);
            ASSERT_TRUE(argumentBuffer.IsValid());
            data.buffers.push_back({upload, BufferUsageFlagBit::TRANSFER_SRC, sizeof(dispatch), CopyBufferState::HOST_WRITE,
                                    CopyBufferState::HOST_WRITE, true});
            data.buffers.push_back({argumentBuffer, argumentDesc.usage, sizeof(dispatch), CopyBufferState::COMMON, CopyBufferState::COMMON, false});
            data.passes.emplace_back(BufferCopyPass{{kGraphId, 3}, {kGraphId, 4}, 0, 0, sizeof(dispatch)});
            compute.dispatch = ComputeIndirectDispatch{{{kGraphId, 4}, 0, sizeof(dispatch)}};
        }
        ComputeBindingDraft bindings;
        bindings.buffers.push_back({0, 3, {{kGraphId, 0}, 0, 16}, 512, FrameAccessMode::READ});
        bindings.buffers.push_back({0, 1, {{kGraphId, 0}, 0, 16}, 256, FrameAccessMode::READ});
        bindings.buffers.push_back({1, 0, {{kGraphId, 1}, 0, 16}, 0, FrameAccessMode::WRITE});
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(compute, std::move(bindings))));
        compute.sideEffect = true;
        data.passes.emplace_back(compute);
        data.passes.emplace_back(std::move(compute));
        data.passes.emplace_back(BufferCopyPass{{kGraphId, 1}, {kGraphId, 2}, 0, 0, 16});
        data.exports.push_back({{kGraphId, 2}, 0, 16});
        const auto                                     graph = std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data));
        CounterPtr<ComputePipeline>                    previousPipeline;
        std::shared_ptr<const MetalDirectBindingTable> previousTable;
        std::vector<uint8_t>                           rawResult;
        for (uint32_t round = 0; round < 2; ++round) {
            const auto begun = backend->BeginFrameSlot();
            ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
            auto compiled = backend->CompileFrame(std::get<BackendFrameSlot>(begun), graph);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
            auto        plan   = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
            const auto &native = static_cast<const MetalCompiledFrame &>(*plan);
            const auto &first  = std::get<MetalComputeStep>(native.encoder->steps[indirect ? 1 : 0]);
            const auto &second = std::get<MetalComputeStep>(native.encoder->steps[indirect ? 2 : 1]);
            ASSERT_EQ(first.sets.size(), 2u);
            ASSERT_EQ(second.sets.size(), 2u);
            EXPECT_EQ(first.pipeline.Get(), second.pipeline.Get());
            EXPECT_EQ(first.sets[0].table.get(), second.sets[0].table.get());
            EXPECT_EQ(first.sets[1].table.get(), second.sets[1].table.get());
            if (round) {
                EXPECT_EQ(first.pipeline.Get(), previousPipeline.Get());
                EXPECT_NE(first.sets[0].table.get(), previousTable.get());
                device->GetFrameComputePipelineCache().Clear();
                previousPipeline.Reset(nullptr);
                previousTable.reset();
                EXPECT_EQ(first.pipeline->GetRef(), 2u);
            } else {
                previousPipeline = first.pipeline;
                previousTable    = first.sets[0].table;
            }
            auto dispatched = backend->DispatchEncode(plan);
            ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
            auto collected = backend->TryCollectEncode(std::get<EncodingTicket>(dispatched));
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
            auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
            ASSERT_TRUE(SubmitAndReadback(*backend, recorded, readback, 16, rawResult));
        }
        std::array<uint32_t, 4> result{};
        std::memcpy(result.data(), rawResult.data(), sizeof(result));
        for (uint32_t i = 0; i < 4; ++i)
            EXPECT_EQ(result[i], 81u + i);
    }
}


TEST_F(AuroraMetalTest, FrameContextRejectsInvalidComputeDeclarations)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
    auto backend = CreateTestMetalBackend(device, 1);
    ASSERT_NE(backend, nullptr);

    FrameGraphData data;
    data.passes.push_back(FrameComputePass{});
    auto graph = std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data));

    auto begun = backend->BeginFrameSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
    auto compiled = backend->CompileFrame(std::get<BackendFrameSlot>(begun), graph);
    ASSERT_TRUE(std::holds_alternative<FrameError>(compiled));
    EXPECT_EQ(std::get<FrameError>(compiled).code, FrameErrorCode::COMPILE_FAILED);
}


TEST_F(AuroraMetalTest, CustomFailureCanBeDiscardedBeforeSlotReuse)
{
    class Callback final : public FrameCustomPassEncoder {
    public:
        mutable uint32_t     calls = 0;
        FrameOperationResult Encode(FrameCustomPassContext &context) const noexcept override
        {
            ++calls;
            auto encoder = context.command.CreateComputeEncoder();
            return FrameError{FrameErrorCode::ENCODE_FAILED, "Custom failed after creating an encoder"};
        }
    };
    auto *device = GetDevice();
    ASSERT_TRUE(device);
    auto backend = CreateTestMetalBackend(device, 1);
    ASSERT_TRUE(backend);
    Buffer::Descriptor bufferDesc;
    bufferDesc.size  = kSize * kSize * 4;
    bufferDesc.usage = BufferUsageFlagBit::STORAGE;
    const auto buffer = CreateTestBuffer(*backend, bufferDesc);
    ASSERT_TRUE(buffer.IsValid());
    auto           first  = std::make_shared<Callback>();
    auto           second = std::make_shared<Callback>();
    FrameGraphData data;
    data.buffers.push_back({buffer, bufferDesc.usage, bufferDesc.size, CopyBufferState::COMMON, CopyBufferState::COMMON, false});
    for (const auto &callback : {first, second}) {
        FrameCustomPass pass;
        pass.encoder = callback;
        pass.buffers.push_back({0, 0, {{kGraphId, 0}, 0, bufferDesc.size}, 0, FrameAccessMode::WRITE, FrameBufferBindingKind::STORAGE});
        pass.sideEffect = true;
        data.passes.emplace_back(std::move(pass));
    }
    auto begun = backend->BeginFrameSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
    const auto slot     = std::get<BackendFrameSlot>(begun);
    auto       compiled = backend->CompileFrame(slot, std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data)));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto dispatched = backend->DispatchEncode(plan);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    EXPECT_FALSE(plan);
    const auto result = backend->TryCollectEncode(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<EncodingFailed>(result));
    EXPECT_EQ(std::get<EncodingFailed>(result).error.code, FrameErrorCode::ENCODE_FAILED);
    EXPECT_EQ(first->calls, 1u);
    EXPECT_EQ(second->calls, 0u);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->DiscardFrameSlot(slot)));
    Image::Descriptor imageDesc;
    imageDesc.format = PixelFormat::RGBA8_UNORM;
    imageDesc.extent = {kSize, kSize, 1};
    imageDesc.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
    const auto image = CreateTestImage(*backend, imageDesc);
    ASSERT_TRUE(image.IsValid());
    bufferDesc.usage    = BufferUsageFlagBit::TRANSFER_DST;
    bufferDesc.memory   = MemoryType::CPU_TO_GPU;
    const auto readback = CreateTestBuffer(*backend, bufferDesc);
    ASSERT_TRUE(readback.IsValid());
    begun = backend->BeginFrameSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
    compiled = backend->CompileFrame(std::get<BackendFrameSlot>(begun), BuildClearReadbackGraph(image, imageDesc, readback));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    dispatched = backend->DispatchEncode(plan);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto collected = backend->TryCollectEncode(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto                 recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    std::vector<uint8_t> pixels;
    ASSERT_TRUE(SubmitAndReadback(*backend, recorded, readback, bufferDesc.size, pixels));
    plan.reset();
    EXPECT_NEAR(pixels[0], 64, 1);
    EXPECT_NEAR(pixels[1], 128, 1);
}


#endif
