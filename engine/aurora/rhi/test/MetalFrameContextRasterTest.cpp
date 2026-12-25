#include "MetalFrameContextTestSupport.h"
#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)

TEST_F(AuroraMetalTest, FrameContextRejectsForeignAndForgedPlansBeforeConsumingIssuedPlan)
{
    class Callback final : public FrameCustomPassEncoder {
    public:
        mutable uint32_t     calls = 0;
        FrameOperationResult Encode(FrameCustomPassContext &) const noexcept override
        {
            ++calls;
            return FrameOperationComplete{};
        }
    };
    class UnknownPlan final : public BackendCompiledFrame {
    public:
        CompiledFrameIdentity identity;
        CompiledFrameIdentity GetIdentity() const noexcept override
        {
            return identity;
        }
    };
    auto *device = GetDevice();
    ASSERT_TRUE(device);
    auto first  = CreateTestMetalBackend(device, 1);
    auto second = CreateTestMetalBackend(device, 1);
    ASSERT_TRUE(first && second);
    const auto      callback = std::make_shared<Callback>();
    FrameGraphData  data;
    FrameCustomPass pass;
    pass.encoder    = callback;
    pass.sideEffect = true;
    data.passes.emplace_back(std::move(pass));
    const auto begun = first->BeginFrameSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
    const auto slot     = std::get<BackendFrameSlot>(begun);
    auto       compiled = first->CompileFrame(slot, std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data)));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto plan                                      = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto forged                                    = std::make_unique<UnknownPlan>();
    forged->identity                               = plan->GetIdentity();
    std::unique_ptr<BackendCompiledFrame> unknown  = std::move(forged);
    const auto                            rejected = first->DispatchEncode(unknown);
    ASSERT_TRUE(std::holds_alternative<FrameError>(rejected));
    EXPECT_EQ(std::get<FrameError>(rejected).code, FrameErrorCode::WRONG_CONTEXT);
    EXPECT_TRUE(unknown);
    EXPECT_TRUE(std::holds_alternative<FrameError>(second->DispatchEncode(plan)));
    EXPECT_TRUE(plan);
    EXPECT_EQ(callback->calls, 0u);
    const auto dispatched = first->DispatchEncode(plan);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    EXPECT_FALSE(plan);
    EXPECT_TRUE(std::holds_alternative<FrameError>(first->DispatchEncode(plan)));
    auto collected = first->TryCollectEncode(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    EXPECT_EQ(callback->calls, 1u);
    std::get<std::unique_ptr<RecordedFrame>>(collected).reset();
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(first->DiscardFrameSlot(slot)));
}


TEST_F(AuroraMetalTest, NativeRecordingFailureCannotPublishReceiptAndReleasesConsumedPlan)
{
    class Callback final : public FrameCustomPassEncoder {
    public:
        mutable uint32_t     calls = 0;
        FrameOperationResult Encode(FrameCustomPassContext &context) const noexcept override
        {
            ++calls;
            Image         unknownOwner;
            RenderingInfo info;
            info.numColors       = 1;
            info.colors[0].image = &unknownOwner;
            auto encoder         = context.command.CreateGraphicsEncoder();
            encoder->BeginRendering(info);
            return FrameOperationComplete{};
        }
    };
    auto *device = GetDevice();
    ASSERT_TRUE(device);
    auto backend = CreateTestMetalBackend(device, 1);
    ASSERT_TRUE(backend);
    const auto     callback = std::make_shared<Callback>();
    FrameGraphData data;
    for (uint32_t i = 0; i < 2; ++i) {
        FrameCustomPass pass;
        pass.encoder    = callback;
        pass.sideEffect = true;
        data.passes.emplace_back(std::move(pass));
    }
    const auto begun = backend->BeginFrameSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
    const auto slot     = std::get<BackendFrameSlot>(begun);
    auto       compiled = backend->CompileFrame(slot, std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data)));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto       plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    const auto dispatched = backend->DispatchEncode(plan);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    EXPECT_FALSE(plan);
    const auto collected = backend->TryCollectEncode(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<EncodingFailed>(collected));
    EXPECT_EQ(std::get<EncodingFailed>(collected).error.code, FrameErrorCode::ENCODE_FAILED);
    EXPECT_EQ(std::get<EncodingFailed>(collected).error.cause.code, GpuErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(callback->calls, 1u);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->DiscardFrameSlot(slot)));
    EXPECT_TRUE(std::holds_alternative<BackendFrameSlot>(backend->BeginFrameSlot()));
}


TEST_F(AuroraMetalTest, ComputeInputValidationPreservesLease)
{
    auto *device = GetDevice();
    ASSERT_TRUE(device);
    const char                         *source = R"MSL(
#include <metal_stdlib>
using namespace metal;
kernel void CSMain(constant uint &input [[buffer(0)]], device uint *output [[buffer(1)]], uint id [[thread_position_in_grid]]) {
    output[id] = input + id;
}
)MSL";
    auto backend = CreateTestMetalBackend(device, 1);
    ASSERT_TRUE(backend);
    for (uint32_t fault = 0; fault < 10; ++fault) {
        SCOPED_TRACE(fault);
        ShaderReflection reflection;
        ShaderResource   uniform;
        uniform.name   = "input";
        uniform.type   = ShaderResourceType::UNIFORM_BUFFER_DYNAMIC;
        uniform.stages = ShaderStageFlagBit::CS;
        reflection.resources.push_back(uniform);
        reflection.blocks.push_back(FixtureUniformBlock(0, 0, "input", false));
        reflection.nativeBindings.push_back({0, 0, ShaderStageFlagBit::CS, 0, ShaderNativeCategory::METAL_BUFFER});
        ShaderResource storage;
        storage.name          = "output";
        storage.type          = ShaderResourceType::STORAGE_BUFFER;
        storage.binding       = 1;
        storage.access        = ShaderResourceAccess::READ_WRITE;
        storage.bufferKind    = ShaderBufferKind::STRUCTURED;
        storage.elementStride = 4;
        storage.stages        = ShaderStageFlagBit::CS;
        reflection.resources.push_back(storage);
        reflection.nativeBindings.push_back({0, 1, ShaderStageFlagBit::CS, 1, ShaderNativeCategory::METAL_BUFFER});
        reflection.threadGroupSize[0] = reflection.threadGroupSize[1] = reflection.threadGroupSize[2] = 1;
        if (fault == 6)
            reflection.threadGroupSize[0] = 0;
        if (fault == 7)
            reflection.threadGroupSize[0] = UINT32_MAX;
        if (fault == 9)
            reflection.threadGroupSize[0] = reflection.threadGroupSize[1] = 1024;
        ShaderHandle shader;
        if (fault == 0) {
            reflection.resources[0].stages     = ShaderStageFlagBit::VS;
            reflection.resources[1].stages     = ShaderStageFlagBit::FS;
            reflection.nativeBindings[0].stage = ShaderStageFlagBit::VS;
            reflection.nativeBindings[1].stage = ShaderStageFlagBit::FS;
            shader                             = MakeMetalFixtureShader(*backend, R"MSL(
#include <metal_stdlib>
using namespace metal;
vertex float4 VSMain(uint id [[vertex_id]], constant uint &input [[buffer(0)]]) {
    return float4(float(id) + float(input), 0, 0, 1);
}
fragment float4 FSMain(device uint *output [[buffer(1)]]) {
    output[0] = 1; return float4(1);
}
)MSL",
                                                                        reflection, true);
        } else {
            shader = MakeMetalFixtureShader(*backend, source, reflection, false);
        }
        ASSERT_TRUE(shader.IsValid());
        Buffer::Descriptor desc;
        desc.size   = 512;
        desc.usage  = fault == 1 ? BufferUsageFlagBit::TRANSFER_SRC : BufferUsageFlagBit::UNIFORM;
        desc.memory = fault == 8 ? static_cast<MemoryType>(255) : MemoryType::CPU_TO_GPU;
        if (fault == 8) {
            BackendBufferDesc badDesc{desc.size, desc.usage, desc.memory};
            EXPECT_TRUE(std::holds_alternative<FrameError>(backend->CreateBuffer(badDesc)));
            continue;
        }
        const auto input = CreateTestBuffer(*backend, desc);
        ASSERT_TRUE(input.IsValid());
        const auto inputUsage = desc.usage;
        desc.usage            = fault == 4 ? BufferUsageFlagBit::TRANSFER_DST : BufferUsageFlagBit::STORAGE;
        desc.memory           = MemoryType::GPU_ONLY;
        const auto output     = CreateTestBuffer(*backend, desc);
        ASSERT_TRUE(output.IsValid());
        FrameGraphData data;
        RegisterGraphShader(data, *backend, shader);
        data.buffers.push_back({input, inputUsage, 512, CopyBufferState::HOST_WRITE, CopyBufferState::HOST_WRITE, true});
        data.buffers.push_back({output, desc.usage, 512, CopyBufferState::COMMON, CopyBufferState::COMMON, false});
        FrameComputePass pass;
        pass.shader   = shader;
        pass.dispatch = CmdDispatch{1, 1, 1};
        ComputeBindingDraft bindings;
        bindings.buffers.push_back(
            {0, 0, {{kGraphId, 0}, fault == 2 ? 4u : 0u, 16}, fault == 3 ? 4u : (fault == 5 ? 512u : 0u), FrameAccessMode::READ});
        bindings.buffers.push_back({0, 1, {{kGraphId, 1}, 0, 16}, 0, FrameAccessMode::WRITE});
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(pass, std::move(bindings))));
        pass.sideEffect = true;
        data.passes.emplace_back(std::move(pass));
        const auto begun = backend->BeginFrameSlot();
        ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
        const auto slot     = std::get<BackendFrameSlot>(begun);
        const auto compiled = backend->CompileFrame(slot, std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data)));
        ASSERT_TRUE(std::holds_alternative<FrameError>(compiled));
        EXPECT_EQ(std::get<FrameError>(compiled).code, fault == 6 ? FrameErrorCode::UNSUPPORTED : FrameErrorCode::INVALID_ARGUMENT)
            << std::get<FrameError>(compiled).message;
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->DiscardFrameSlot(slot)));
    }
}


TEST_F(AuroraMetalTest, StorageDynamicOffsetsUseNativeTypeAlignment)
{
    auto *device = GetDevice();
    ASSERT_TRUE(device);
    const char      *source = R"MSL(
#include <metal_stdlib>
using namespace metal;
kernel void CSMain(device const uint *input [[buffer(0)]], device uint *output [[buffer(1)]]) {
    output[0] = input[0];
}
)MSL";
    ShaderReflection reflection;
    ShaderResource   inputResource;
    inputResource.name          = "input";
    inputResource.type          = ShaderResourceType::STORAGE_BUFFER_DYNAMIC;
    inputResource.access        = ShaderResourceAccess::READ_ONLY;
    inputResource.bufferKind    = ShaderBufferKind::STRUCTURED;
    inputResource.elementStride = 4;
    inputResource.stages        = ShaderStageFlagBit::CS;
    ShaderResource outputResource;
    outputResource.name           = "output";
    outputResource.access         = ShaderResourceAccess::READ_WRITE;
    outputResource.bufferKind     = ShaderBufferKind::STRUCTURED;
    outputResource.elementStride  = 4;
    outputResource.stages         = ShaderStageFlagBit::CS;
    outputResource.type           = ShaderResourceType::STORAGE_BUFFER;
    outputResource.binding        = 1;
    reflection.resources          = {inputResource, outputResource};
    reflection.nativeBindings     = {{0, 0, ShaderStageFlagBit::CS, 0, ShaderNativeCategory::METAL_BUFFER},
                                     {0, 1, ShaderStageFlagBit::CS, 1, ShaderNativeCategory::METAL_BUFFER}};
    reflection.threadGroupSize[0] = reflection.threadGroupSize[1] = reflection.threadGroupSize[2] = 1;
    auto backend = CreateTestMetalBackend(device, 1);
    ASSERT_TRUE(backend);
    const auto shader = MakeMetalFixtureShader(*backend, source, reflection, false);
    ASSERT_TRUE(shader.IsValid());
    Buffer::Descriptor desc;
    desc.size        = 16;
    desc.usage       = BufferUsageFlagBit::STORAGE;
    desc.memory      = MemoryType::CPU_TO_GPU;
    const auto input = CreateTestBuffer(*backend, desc);
    ASSERT_TRUE(input.IsValid());
    const std::array<uint32_t, 4> values{10, 20, 30, 40};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
        backend->WriteHostBuffer(input, 0, std::as_bytes(std::span<const uint32_t>(values)))));
    desc.memory       = MemoryType::GPU_TO_CPU;
    const auto output = CreateTestBuffer(*backend, desc);
    ASSERT_TRUE(output.IsValid());
    for (uint32_t offset : {1u, 4u}) {
        FrameGraphData data;
        RegisterGraphShader(data, *backend, shader);
        data.buffers.push_back({input, desc.usage, 16, CopyBufferState::HOST_WRITE, CopyBufferState::HOST_WRITE, true});
        data.buffers.push_back({output, desc.usage, 16, CopyBufferState::COMMON, CopyBufferState::HOST_READ, false});
        FrameComputePass pass;
        pass.shader = shader;
        ComputeBindingDraft bindings;
        bindings.buffers = {{0, 0, {{kGraphId, 0}, 4, 4}, offset, FrameAccessMode::READ}, {0, 1, {{kGraphId, 1}, 0, 4}, 0, FrameAccessMode::WRITE}};
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(pass, std::move(bindings))));
        data.passes.emplace_back(std::move(pass));
        data.exports.push_back({{kGraphId, 1}, 0, 4});
        auto begun = backend->BeginFrameSlot();
        ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
        const auto slot     = std::get<BackendFrameSlot>(begun);
        auto       compiled = backend->CompileFrame(slot, std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data)));
        if (offset == 1) {
            ASSERT_TRUE(std::holds_alternative<FrameError>(compiled));
            EXPECT_EQ(std::get<FrameError>(compiled).code, FrameErrorCode::COMPILE_FAILED);
            EXPECT_NE(std::get<FrameError>(compiled).message.find("Compute storage buffer range does not match the shader storage shape"),
                      std::string::npos);
            EXPECT_NE(std::get<FrameError>(compiled).message.find("pass=0"), std::string::npos);
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->DiscardFrameSlot(slot)));
            continue;
        }
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto dispatched = backend->DispatchEncode(plan);
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
        auto collected = backend->TryCollectEncode(std::get<EncodingTicket>(dispatched));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
        auto                 recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
        std::vector<uint8_t> raw;
        ASSERT_TRUE(SubmitAndReadback(*backend, recorded, output, 4, raw));
        plan.reset();
        uint32_t value = 0;
        std::memcpy(&value, raw.data(), sizeof(value));
        EXPECT_EQ(value, 30u);
    }
}


TEST_F(AuroraMetalTest, CustomWithoutResourcesExecutesAndRejectsForgedImageUsage)
{
    class Callback final : public FrameCustomPassEncoder {
    public:
        mutable uint32_t     calls = 0;
        FrameOperationResult Encode(FrameCustomPassContext &) const noexcept override
        {
            ++calls;
            return FrameOperationComplete{};
        }
    };
    auto *device = GetDevice();
    ASSERT_TRUE(device);
    auto backend = CreateTestMetalBackend(device, 1);
    ASSERT_TRUE(backend);
    auto            callback = std::make_shared<Callback>();
    FrameCustomPass pass;
    pass.encoder    = callback;
    pass.sideEffect = true;
    FrameGraphData data;
    data.passes.emplace_back(pass);
    auto begun = backend->BeginFrameSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
    auto compiled = backend->CompileFrame(std::get<BackendFrameSlot>(begun), std::make_shared<const FrozenFrameGraph>(kGraphId, data));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto dispatched = backend->DispatchEncode(plan);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto collected = backend->TryCollectEncode(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(backend->SubmitFrame(recorded)));
    plan.reset();
    ASSERT_TRUE(WaitForCompletion(*backend));
    EXPECT_EQ(callback->calls, 1u);

    FrameGraphImage image;
    image.descriptor.extent = {4, 4, 1};
    image.descriptor.format = PixelFormat::RGBA8_UNORM;
    image.descriptor.usage  = ImageUsageFlagBit::SAMPLED;
    image.image             = CreateTestImage(*backend, image.descriptor);
    ASSERT_TRUE(image.image.IsValid());
    image.descriptor.usage = ImageUsageFlagBit::STORAGE;
    image.initial = image.final = ImageLayout::GENERAL;
    image.initialized           = true;
    data.images.push_back(image);
    pass.images.push_back({0, 0, {kGraphId, 0}, {}, FrameAccessMode::READ, FrameImageBindingKind::STORAGE});
    data.passes[0] = pass;
    begun          = backend->BeginFrameSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
    compiled = backend->CompileFrame(std::get<BackendFrameSlot>(begun), std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data)));
    ASSERT_TRUE(std::holds_alternative<FrameError>(compiled));
    EXPECT_EQ(std::get<FrameError>(compiled).code, FrameErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(callback->calls, 1u);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(backend->DiscardFrameSlot(std::get<BackendFrameSlot>(begun))));
}


TEST_F(AuroraMetalTest, FrameContextResolvesMsaa)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
    auto backend = CreateTestMetalBackend(device, 1);
    ASSERT_NE(backend, nullptr);

    Image::Descriptor msaaDesc;
    msaaDesc.format  = PixelFormat::RGBA8_UNORM;
    msaaDesc.extent  = {kSize, kSize, 1};
    msaaDesc.samples = SampleCount::X4;
    msaaDesc.usage   = ImageUsageFlagBit::RENDER_TARGET;
    msaaDesc.memory  = MemoryType::GPU_ONLY;
    const auto msaa  = CreateTestImage(*backend, msaaDesc);
    ASSERT_TRUE(msaa.IsValid());

    Image::Descriptor resolveDesc;
    resolveDesc.format  = PixelFormat::RGBA8_UNORM;
    resolveDesc.extent  = {kSize, kSize, 1};
    resolveDesc.samples = SampleCount::X1;
    resolveDesc.usage   = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
    resolveDesc.memory  = MemoryType::GPU_ONLY;
    const auto resolve  = CreateTestImage(*backend, resolveDesc);
    ASSERT_TRUE(resolve.IsValid());

    Buffer::Descriptor bufferDesc;
    bufferDesc.size     = kSize * kSize * 4;
    bufferDesc.usage    = BufferUsageFlagBit::TRANSFER_DST;
    bufferDesc.memory   = MemoryType::CPU_TO_GPU;
    const auto readback = CreateTestBuffer(*backend, bufferDesc);
    ASSERT_TRUE(readback.IsValid());

    FrameGraphData   data;
    FrameGraphBuffer buffer;
    buffer.buffer  = readback;
    buffer.usage   = bufferDesc.usage;
    buffer.size    = bufferDesc.size;
    buffer.initial = CopyBufferState::COMMON;
    buffer.final   = CopyBufferState::HOST_READ;
    data.buffers.push_back(buffer);

    FrameGraphImage msaaImage;
    msaaImage.image      = msaa;
    msaaImage.descriptor = msaaDesc;
    msaaImage.initial    = ImageLayout::UNDEFINED;
    msaaImage.final      = ImageLayout::COLOR_ATTACHMENT;
    data.images.push_back(msaaImage);

    FrameGraphImage resolveImage;
    resolveImage.image      = resolve;
    resolveImage.descriptor = resolveDesc;
    resolveImage.initial    = ImageLayout::UNDEFINED;
    resolveImage.final      = ImageLayout::TRANSFER_SRC;
    data.images.push_back(resolveImage);

    FrameRasterPass raster;
    raster.color        = GraphImageHandle{kGraphId, 0};
    raster.colorResolve = RasterColorResolve{GraphImageHandle{kGraphId, 1}, {}};
    raster.load         = LoadOp::CLEAR;
    raster.clear        = ClearValue(0.2f, 0.4f, 0.8f, 1.0f);
    data.passes.push_back(raster);

    BufferImageCopyPass copy;
    copy.buffer                 = GraphBufferHandle{kGraphId, 0};
    copy.image                  = GraphImageHandle{kGraphId, 1};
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
        EXPECT_EQ(pixels[i * 4 + 0], 51);
        EXPECT_EQ(pixels[i * 4 + 1], 102);
        EXPECT_EQ(pixels[i * 4 + 2], 204);
        EXPECT_EQ(pixels[i * 4 + 3], 255);
    }
}


TEST_F(AuroraMetalTest, ResolveHonorsColorAndDepthStoreActions)
{
    auto *device = GetDevice();
    ASSERT_TRUE(device);
    auto backend = CreateTestMetalBackend(device, 1);
    ASSERT_TRUE(backend);
    ShaderReflection reflection;
    ShaderResource   depthResource;
    depthResource.name    = "depth";
    depthResource.type    = ShaderResourceType::SAMPLED_IMAGE;
    depthResource.stages  = ShaderStageFlagBit::FS;
    depthResource.texture = {ShaderTextureDimension::D2, ShaderScalarType::FLOAT, 1, false, false};
    reflection.resources.push_back(depthResource);
    ShaderResource samplerResource;
    samplerResource.name    = "sam";
    samplerResource.type    = ShaderResourceType::SAMPLER;
    samplerResource.binding = 1;
    samplerResource.sampler = ShaderSamplerType::REGULAR;
    samplerResource.stages  = ShaderStageFlagBit::FS;
    reflection.resources.push_back(samplerResource);
    reflection.nativeBindings = {{0, 0, ShaderStageFlagBit::FS, 0, ShaderNativeCategory::METAL_TEXTURE},
                                 {0, 1, ShaderStageFlagBit::FS, 0, ShaderNativeCategory::METAL_SAMPLER}};
    const auto shader         = MakeFullscreenShader(*backend, R"MSL(
#include <metal_stdlib>
using namespace metal;
vertex float4 VSMain(uint id [[vertex_id]]) {
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * 2 - 1, 0, 1);
}
fragment float4 FSMain(float4 p [[position]], depth2d<float> depth [[texture(0)]], sampler sam [[sampler(0)]]) {
    float d = depth.sample(sam, p.xy / 8, level(0));
    return float4(d, d, d, 1);
}
)MSL",
                                                     &reflection);
    ASSERT_TRUE(shader.IsValid());
    const auto shaderRefl = backend->GetShaderReflection(shader);
    ASSERT_TRUE(shaderRefl);
    Sampler::Descriptor samplerDesc;
    samplerDesc.minFilter  = samplerDesc.magFilter = Filter::NEAREST;
    samplerDesc.mipmapMode = MipFilter::NEAREST;
    const auto sampler     = CreateTestSampler(*backend, samplerDesc);
    ASSERT_TRUE(sampler.IsValid());
    constexpr uint64_t imageBytes = kSize * kSize * 4;
    for (const auto store : {StoreOp::DONT_CARE, StoreOp::STORE}) {
        SCOPED_TRACE(static_cast<uint32_t>(store));
        Image::Descriptor colorDesc;
        colorDesc.format         = PixelFormat::RGBA8_UNORM;
        colorDesc.extent         = {kSize, kSize, 1};
        colorDesc.samples        = SampleCount::X4;
        colorDesc.usage          = ImageUsageFlagBit::RENDER_TARGET;
        auto depthDesc           = colorDesc;
        depthDesc.format         = PixelFormat::D32;
        depthDesc.usage          = ImageUsageFlagBit::DEPTH_STENCIL;
        auto colorResolveDesc    = colorDesc;
        colorResolveDesc.samples = SampleCount::X1;
        colorResolveDesc.usage |= ImageUsageFlagBit::TRANSFER_SRC;
        auto depthResolveDesc    = depthDesc;
        depthResolveDesc.samples = SampleCount::X1;
        depthResolveDesc.usage |= ImageUsageFlagBit::SAMPLED;
        const std::array descriptors{colorDesc, depthDesc, colorResolveDesc, depthResolveDesc, colorResolveDesc};
        FrameGraphData   data;
        RegisterGraphShader(data, *backend, shader);
        RegisterGraphSampler(data, *backend, sampler);
        for (const auto &desc : descriptors) {
            const auto image = CreateTestImage(*backend, desc);
            ASSERT_TRUE(image.IsValid());
            FrameGraphImage input;
            input.image      = image;
            input.descriptor = desc;
            input.initial    = ImageLayout::UNDEFINED;
            input.final      = ImageLayout::GENERAL;
            data.images.push_back(std::move(input));
        }
        Buffer::Descriptor bufferDesc;
        bufferDesc.size     = imageBytes * 2;
        bufferDesc.usage    = BufferUsageFlagBit::TRANSFER_DST;
        bufferDesc.memory   = MemoryType::CPU_TO_GPU;
        const auto readback = CreateTestBuffer(*backend, bufferDesc);
        ASSERT_TRUE(readback.IsValid());
        data.buffers.push_back({readback, bufferDesc.usage, bufferDesc.size, CopyBufferState::COMMON, CopyBufferState::HOST_READ, false});
        FrameRasterPass raster;
        raster.color          = {kGraphId, 0};
        raster.load           = LoadOp::CLEAR;
        raster.store          = store;
        raster.clear          = ClearValue(0.2f, 0.4f, 0.8f, 1);
        raster.colorResolve   = RasterColorResolve{{kGraphId, 2}, {}};
        raster.depth          = RasterDepthAttachment{{kGraphId, 1}, LoadOp::CLEAR, store, 0.25f, {}};
        raster.depth->resolve = RasterDepthResolve{{kGraphId, 3}, {}, DepthResolveMode::MINIMUM};
        data.passes.emplace_back(raster);
        if (store == StoreOp::STORE) {
            raster.load         = LoadOp::LOAD;
            raster.store        = StoreOp::DONT_CARE;
            raster.depth->load  = LoadOp::LOAD;
            raster.depth->store = StoreOp::DONT_CARE;
            data.passes.emplace_back(std::move(raster));
        }
        FrameRasterPass sample;
        sample.color = {kGraphId, 4};
        sample.load  = LoadOp::CLEAR;
        RasterDraw draw;
        draw.shader              = shader;
        draw.command.vertexCount = 3;
        RasterBindingDraft bindings;
        bindings.images   = {{0, 0, {kGraphId, 3}, {ImageViewType::VIEW_2D, 0, 1, 0, 1}}};
        bindings.samplers = {{0, 1, sampler}};
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, *shaderRefl, std::move(bindings))));
        sample.draws.push_back(std::move(draw));
        data.passes.emplace_back(std::move(sample));
        for (uint32_t i = 0; i < 2; ++i) {
            BufferImageCopyPass copy;
            copy.buffer                 = {kGraphId, 0};
            copy.image                  = {kGraphId, i ? 4u : 2u};
            copy.direction              = ImageCopyDirection::IMAGE_TO_BUFFER;
            copy.region.bufferOffset    = imageBytes * i;
            copy.region.imageExtent     = {kSize, kSize, 1};
            copy.region.subRange.layers = 1;
            data.passes.emplace_back(copy);
        }
        data.exports.push_back({{kGraphId, 0}, 0, bufferDesc.size});
        const auto begun = backend->BeginFrameSlot();
        ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
        auto compiled = backend->CompileFrame(std::get<BackendFrameSlot>(begun), std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data)));
        if (const auto *error = std::get_if<FrameError>(&compiled))
            FAIL() << error->message;
        auto       plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
        const auto dispatched = backend->DispatchEncode(plan);
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
        EXPECT_FALSE(plan);
        auto collected = backend->TryCollectEncode(std::get<EncodingTicket>(dispatched));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
        auto                 recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
        std::vector<uint8_t> pixels;
        ASSERT_TRUE(SubmitAndReadback(*backend, recorded, readback, bufferDesc.size, pixels));
        for (uint32_t pixel = 0; pixel < kSize * kSize; ++pixel) {
            EXPECT_EQ(pixels[pixel * 4], 51u);
            EXPECT_EQ(pixels[pixel * 4 + 1], 102u);
            EXPECT_EQ(pixels[pixel * 4 + 2], 204u);
            EXPECT_EQ(pixels[pixel * 4 + 3], 255u);
            for (uint32_t channel = 0; channel < 3; ++channel)
                EXPECT_NEAR(pixels[imageBytes + pixel * 4 + channel], 64, 1);
            EXPECT_EQ(pixels[imageBytes + pixel * 4 + 3], 255u);
        }
    }
}


TEST_F(AuroraMetalTest, FrameContextClearsDepthAttachment)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
    auto backend = CreateTestMetalBackend(device, 1);
    ASSERT_NE(backend, nullptr);

    Image::Descriptor colorDesc;
    colorDesc.format = PixelFormat::RGBA8_UNORM;
    colorDesc.extent = {kSize, kSize, 1};
    colorDesc.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
    colorDesc.memory = MemoryType::GPU_ONLY;
    const auto color = CreateTestImage(*backend, colorDesc);
    ASSERT_TRUE(color.IsValid());

    Image::Descriptor depthDesc;
    depthDesc.format = PixelFormat::D32;
    depthDesc.extent = {kSize, kSize, 1};
    depthDesc.usage  = ImageUsageFlagBit::DEPTH_STENCIL;
    depthDesc.memory = MemoryType::GPU_ONLY;
    const auto depth = CreateTestImage(*backend, depthDesc);
    ASSERT_TRUE(depth.IsValid());

    Buffer::Descriptor bufferDesc;
    bufferDesc.size     = kSize * kSize * 4;
    bufferDesc.usage    = BufferUsageFlagBit::TRANSFER_DST;
    bufferDesc.memory   = MemoryType::CPU_TO_GPU;
    const auto readback = CreateTestBuffer(*backend, bufferDesc);
    ASSERT_TRUE(readback.IsValid());

    FrameGraphData   data;
    FrameGraphBuffer buffer;
    buffer.buffer  = readback;
    buffer.usage   = bufferDesc.usage;
    buffer.size    = bufferDesc.size;
    buffer.initial = CopyBufferState::COMMON;
    buffer.final   = CopyBufferState::HOST_READ;
    data.buffers.push_back(buffer);

    FrameGraphImage colorImage;
    colorImage.image      = color;
    colorImage.descriptor = colorDesc;
    colorImage.initial    = ImageLayout::UNDEFINED;
    colorImage.final      = ImageLayout::TRANSFER_SRC;
    data.images.push_back(colorImage);

    FrameGraphImage depthImage;
    depthImage.image      = depth;
    depthImage.descriptor = depthDesc;
    depthImage.initial    = ImageLayout::UNDEFINED;
    depthImage.final      = ImageLayout::DEPTH_STENCIL_ATTACHMENT;
    data.images.push_back(depthImage);

    FrameRasterPass raster;
    raster.color = GraphImageHandle{kGraphId, 0};
    raster.load  = LoadOp::CLEAR;
    raster.clear = ClearValue(0.2f, 0.4f, 0.8f, 1.0f);
    raster.depth = RasterDepthAttachment{GraphImageHandle{kGraphId, 1}, LoadOp::CLEAR, StoreOp::STORE, 1.0f, {}};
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
    auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto dispatched = backend->DispatchEncode(plan);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto collected = backend->TryCollectEncode(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto                 recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    std::vector<uint8_t> pixels;
    ASSERT_TRUE(SubmitAndReadback(*backend, recorded, readback, bufferDesc.size, pixels));
    EXPECT_EQ(pixels[0], 51);
    EXPECT_EQ(pixels[1], 102);
    EXPECT_EQ(pixels[2], 204);
}


TEST_F(AuroraMetalTest, FrameContextKeepsTwoSlotsInFlight)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
    auto backend = CreateTestMetalBackend(device, 2);
    ASSERT_NE(backend, nullptr);

    Image::Descriptor imageDesc;
    imageDesc.format = PixelFormat::RGBA8_UNORM;
    imageDesc.extent = {kSize, kSize, 1};
    imageDesc.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
    imageDesc.memory = MemoryType::GPU_ONLY;
    const auto image = CreateTestImage(*backend, imageDesc);
    ASSERT_TRUE(image.IsValid());

    auto makeReadback = [&]() {
        Buffer::Descriptor desc;
        desc.size   = kSize * kSize * 4;
        desc.usage  = BufferUsageFlagBit::TRANSFER_DST;
        desc.memory = MemoryType::CPU_TO_GPU;
        return CreateTestBuffer(*backend, desc);
    };
    auto makeGraph = [&](BufferHandle readback) {
        FrameGraphData   data;
        FrameGraphBuffer buffer;
        buffer.buffer  = readback;
        buffer.usage   = BufferUsageFlagBit::TRANSFER_DST;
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

        FrameRasterPass raster;
        raster.color = GraphImageHandle{kGraphId, 0};
        raster.load  = LoadOp::CLEAR;
        raster.clear = ClearValue(0.2f, 0.4f, 0.8f, 1.0f);
        data.passes.push_back(raster);

        BufferImageCopyPass copy;
        copy.buffer                 = GraphBufferHandle{kGraphId, 0};
        copy.image                  = GraphImageHandle{kGraphId, 0};
        copy.direction              = ImageCopyDirection::IMAGE_TO_BUFFER;
        copy.region.imageExtent     = {kSize, kSize, 1};
        copy.region.subRange.layers = 1;
        data.passes.push_back(copy);
        data.exports.push_back(GraphBufferExport{GraphBufferHandle{kGraphId, 0}, 0, kSize * kSize * 4});
        return std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data));
    };

    BufferHandle readbacks[2] = {makeReadback(), makeReadback()};
    ASSERT_TRUE(readbacks[0].IsValid());
    ASSERT_TRUE(readbacks[1].IsValid());

    for (uint32_t i = 0; i < 2; ++i) {
        auto begun = backend->BeginFrameSlot();
        ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
        auto compiled = backend->CompileFrame(std::get<BackendFrameSlot>(begun), makeGraph(readbacks[i]));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto dispatched = backend->DispatchEncode(plan);
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
        auto collected = backend->TryCollectEncode(std::get<EncodingTicket>(dispatched));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
        auto                  recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
        const ReadbackRequest req{i + 1u, ReadbackKind::BUFFER, readbacks[i], {}, 0u, kSize * kSize * 4};
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(backend->SubmitFrame(recorded, {}, {&req, 1})));
    }

    size_t completed = 0;
    for (uint32_t i = 0; i < 2000 && completed < 2; ++i) {
        std::array<FrameCompletion, 2> completions{};
        const auto                     count = backend->PollCompletedFrames(completions);
        for (size_t c = 0; c < count; ++c)
            EXPECT_EQ(completions[c].status, FrameCompletionStatus::COMPLETE);
        completed += count;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(completed, 2u);

    const auto results = backend->ConsumeCompletedReadbacks();
    ASSERT_EQ(results.size(), 2u);
    for (const auto &rb : results) {
        ASSERT_TRUE(rb.succeeded);
        ASSERT_EQ(rb.payload.size(), kSize * kSize * 4);
        EXPECT_EQ(rb.payload[0], 51);
        EXPECT_EQ(rb.payload[1], 102);
        EXPECT_EQ(rb.payload[2], 204);
    }
}


TEST_F(AuroraMetalTest, FrameContextRendersSelectedMipLayer)
{
    constexpr uint32_t baseSize = 16;
    auto              *device   = GetDevice();
    ASSERT_NE(device, nullptr);
    auto backend = CreateTestMetalBackend(device, 1);
    ASSERT_NE(backend, nullptr);

    Image::Descriptor imageDesc;
    imageDesc.format      = PixelFormat::RGBA8_UNORM;
    imageDesc.extent      = {baseSize, baseSize, 1};
    imageDesc.mipLevels   = 2;
    imageDesc.arrayLayers = 2;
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

    FrameGraphData   data;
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
    raster.color     = GraphImageHandle{kGraphId, 0};
    raster.colorView = RasterAttachmentView{1, 1};
    raster.load      = LoadOp::CLEAR;
    raster.clear     = ClearValue(0.2f, 0.4f, 0.8f, 1.0f);
    data.passes.push_back(raster);

    BufferImageCopyPass copy;
    copy.buffer                    = GraphBufferHandle{kGraphId, 0};
    copy.image                     = GraphImageHandle{kGraphId, 0};
    copy.direction                 = ImageCopyDirection::IMAGE_TO_BUFFER;
    copy.region.subRange.level     = 1;
    copy.region.subRange.baseLayer = 1;
    copy.region.subRange.layers    = 1;
    copy.region.imageExtent        = {kSize, kSize, 1};
    data.passes.push_back(copy);
    data.exports.push_back(GraphBufferExport{GraphBufferHandle{kGraphId, 0}, 0, bufferDesc.size});

    auto graph = std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data));
    auto begun = backend->BeginFrameSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
    auto compiled = backend->CompileFrame(std::get<BackendFrameSlot>(begun), graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto dispatched = backend->DispatchEncode(plan);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto collected = backend->TryCollectEncode(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto                 recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    std::vector<uint8_t> pixels;
    ASSERT_TRUE(SubmitAndReadback(*backend, recorded, readback, bufferDesc.size, pixels));
    EXPECT_EQ(pixels[0], 51);
    EXPECT_EQ(pixels[1], 102);
    EXPECT_EQ(pixels[2], 204);
}


TEST_F(AuroraMetalTest, FrameContextResolvesDepth)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
    auto backend = CreateTestMetalBackend(device, 1);
    ASSERT_NE(backend, nullptr);

    Image::Descriptor colorDesc;
    colorDesc.format  = PixelFormat::RGBA8_UNORM;
    colorDesc.extent  = {kSize, kSize, 1};
    colorDesc.usage   = ImageUsageFlagBit::RENDER_TARGET;
    colorDesc.samples = SampleCount::X4;
    colorDesc.memory  = MemoryType::GPU_ONLY;
    const auto color  = CreateTestImage(*backend, colorDesc);
    ASSERT_TRUE(color.IsValid());

    Image::Descriptor depthDesc;
    depthDesc.format  = PixelFormat::D32;
    depthDesc.extent  = {kSize, kSize, 1};
    depthDesc.samples = SampleCount::X4;
    depthDesc.usage   = ImageUsageFlagBit::DEPTH_STENCIL;
    depthDesc.memory  = MemoryType::GPU_ONLY;
    const auto depth  = CreateTestImage(*backend, depthDesc);
    ASSERT_TRUE(depth.IsValid());

    Image::Descriptor resolveDesc;
    resolveDesc.format  = PixelFormat::D32;
    resolveDesc.extent  = {kSize, kSize, 1};
    resolveDesc.usage   = ImageUsageFlagBit::DEPTH_STENCIL | ImageUsageFlagBit::TRANSFER_SRC;
    resolveDesc.memory  = MemoryType::GPU_ONLY;
    const auto resolved = CreateTestImage(*backend, resolveDesc);
    ASSERT_TRUE(resolved.IsValid());

    Image::Descriptor colorResolveDesc;
    colorResolveDesc.format  = PixelFormat::RGBA8_UNORM;
    colorResolveDesc.extent  = {kSize, kSize, 1};
    colorResolveDesc.usage   = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
    colorResolveDesc.memory  = MemoryType::GPU_ONLY;
    const auto colorResolved = CreateTestImage(*backend, colorResolveDesc);
    ASSERT_TRUE(colorResolved.IsValid());

    Buffer::Descriptor bufferDesc;
    bufferDesc.size     = kSize * kSize * 4;
    bufferDesc.usage    = BufferUsageFlagBit::TRANSFER_DST;
    bufferDesc.memory   = MemoryType::CPU_TO_GPU;
    const auto readback = CreateTestBuffer(*backend, bufferDesc);
    ASSERT_TRUE(readback.IsValid());

    FrameGraphData   data;
    FrameGraphBuffer buffer;
    buffer.buffer  = readback;
    buffer.usage   = bufferDesc.usage;
    buffer.size    = bufferDesc.size;
    buffer.initial = CopyBufferState::COMMON;
    buffer.final   = CopyBufferState::HOST_READ;
    data.buffers.push_back(buffer);

    FrameGraphImage colorImage;
    colorImage.image      = color;
    colorImage.descriptor = colorDesc;
    colorImage.initial    = ImageLayout::UNDEFINED;
    colorImage.final      = ImageLayout::COLOR_ATTACHMENT;
    data.images.push_back(colorImage);

    FrameGraphImage depthImage;
    depthImage.image      = depth;
    depthImage.descriptor = depthDesc;
    depthImage.initial    = ImageLayout::UNDEFINED;
    depthImage.final      = ImageLayout::DEPTH_STENCIL_ATTACHMENT;
    data.images.push_back(depthImage);

    FrameGraphImage resolvedImage;
    resolvedImage.image      = resolved;
    resolvedImage.descriptor = resolveDesc;
    resolvedImage.initial    = ImageLayout::UNDEFINED;
    resolvedImage.final      = ImageLayout::TRANSFER_SRC;
    data.images.push_back(resolvedImage);

    FrameGraphImage colorResolvedImage;
    colorResolvedImage.image      = colorResolved;
    colorResolvedImage.descriptor = colorResolveDesc;
    colorResolvedImage.initial    = ImageLayout::UNDEFINED;
    colorResolvedImage.final      = ImageLayout::TRANSFER_SRC;
    data.images.push_back(colorResolvedImage);

    FrameRasterPass raster;
    raster.color        = GraphImageHandle{kGraphId, 0};
    raster.load         = LoadOp::CLEAR;
    raster.clear        = ClearValue(0.2f, 0.4f, 0.8f, 1.0f);
    raster.colorResolve = RasterColorResolve{GraphImageHandle{kGraphId, 3}, {}};
    RasterDepthAttachment depthAttachment{GraphImageHandle{kGraphId, 1}, LoadOp::CLEAR, StoreOp::STORE, 0.5f, {}};
    depthAttachment.resolve = RasterDepthResolve{GraphImageHandle{kGraphId, 2}, {}, DepthResolveMode::MINIMUM};
    raster.depth            = depthAttachment;
    data.passes.push_back(raster);

    BufferImageCopyPass copy;
    copy.buffer                 = GraphBufferHandle{kGraphId, 0};
    copy.image                  = GraphImageHandle{kGraphId, 3};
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
    auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto dispatched = backend->DispatchEncode(plan);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto collected = backend->TryCollectEncode(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto                 recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    std::vector<uint8_t> pixels;
    ASSERT_TRUE(SubmitAndReadback(*backend, recorded, readback, bufferDesc.size, pixels));
    EXPECT_EQ(pixels[0], 51);
    EXPECT_EQ(pixels[1], 102);
    EXPECT_EQ(pixels[2], 204);
}


TEST_F(AuroraMetalTest, FrameContextReusesSlotsAcrossFrames)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
    auto backend = CreateTestMetalBackend(device, 2);
    ASSERT_NE(backend, nullptr);

    Image::Descriptor imageDesc;
    imageDesc.format = PixelFormat::RGBA8_UNORM;
    imageDesc.extent = {kSize, kSize, 1};
    imageDesc.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
    imageDesc.memory = MemoryType::GPU_ONLY;
    const auto image = CreateTestImage(*backend, imageDesc);
    ASSERT_TRUE(image.IsValid());

    Buffer::Descriptor bufferDesc;
    bufferDesc.size     = kSize * kSize * 4;
    bufferDesc.usage    = BufferUsageFlagBit::TRANSFER_DST;
    bufferDesc.memory   = MemoryType::CPU_TO_GPU;
    const auto readback = CreateTestBuffer(*backend, bufferDesc);
    ASSERT_TRUE(readback.IsValid());

    FrameGraphData   data;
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
    raster.clear = ClearValue(0.2f, 0.4f, 0.8f, 1.0f);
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

    for (uint32_t frame = 0; frame < 32; ++frame) {
        auto begun = backend->BeginFrameSlot();
        ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun)) << "frame " << frame;
        auto compiled = backend->CompileFrame(std::get<BackendFrameSlot>(begun), graph);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled)) << "frame " << frame;
        auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto dispatched = backend->DispatchEncode(plan);
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
        auto collected = backend->TryCollectEncode(std::get<EncodingTicket>(dispatched));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
        auto                 recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
        std::vector<uint8_t> pixels;
        ASSERT_TRUE(SubmitAndReadback(*backend, recorded, readback, bufferDesc.size, pixels)) << "frame " << frame;
        EXPECT_EQ(pixels[0], 51) << "frame " << frame;
        EXPECT_EQ(pixels[1], 102) << "frame " << frame;
        EXPECT_EQ(pixels[2], 204) << "frame " << frame;
    }
}


TEST_F(AuroraMetalTest, FrameContextSamplesImageThroughView)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
    auto backend = CreateTestMetalBackend(device, 1);
    ASSERT_NE(backend, nullptr);

    constexpr uint32_t texSize = 8;
    Image::Descriptor  sourceDesc;
    sourceDesc.format = PixelFormat::RGBA8_UNORM;
    sourceDesc.extent = {texSize, texSize, 1};
    sourceDesc.usage  = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
    sourceDesc.memory = MemoryType::GPU_ONLY;
    const auto source = CreateTestImage(*backend, sourceDesc);
    ASSERT_TRUE(source.IsValid());

    Buffer::Descriptor uploadDesc;
    uploadDesc.size   = texSize * texSize * 4;
    uploadDesc.usage  = BufferUsageFlagBit::TRANSFER_SRC;
    uploadDesc.memory = MemoryType::CPU_TO_GPU;
    const auto upload = CreateTestBuffer(*backend, uploadDesc);
    ASSERT_TRUE(upload.IsValid());
    std::vector<uint8_t> uploadPixels(static_cast<size_t>(uploadDesc.size), 0u);
    for (uint32_t i = 0; i < texSize * texSize; ++i) {
        uploadPixels[i * 4 + 0] = 0;
        uploadPixels[i * 4 + 1] = 255;
        uploadPixels[i * 4 + 2] = 0;
        uploadPixels[i * 4 + 3] = 255;
    }
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
        backend->WriteHostBuffer(upload, 0, std::as_bytes(std::span<const uint8_t>(uploadPixels)))));

    Image::Descriptor colorDesc;
    colorDesc.format = PixelFormat::RGBA8_UNORM;
    colorDesc.extent = {kSize, kSize, 1};
    colorDesc.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
    colorDesc.memory = MemoryType::GPU_ONLY;
    const auto color = CreateTestImage(*backend, colorDesc);
    ASSERT_TRUE(color.IsValid());

    Buffer::Descriptor readbackDesc;
    readbackDesc.size   = kSize * kSize * 4;
    readbackDesc.usage  = BufferUsageFlagBit::TRANSFER_DST;
    readbackDesc.memory = MemoryType::CPU_TO_GPU;
    const auto readback = CreateTestBuffer(*backend, readbackDesc);
    ASSERT_TRUE(readback.IsValid());

    const auto sampler = CreateTestSampler(*backend, {});
    ASSERT_TRUE(sampler.IsValid());

    FrameGraphData   data;
    FrameGraphBuffer uploadBuffer;
    uploadBuffer.buffer      = upload;
    uploadBuffer.usage       = uploadDesc.usage;
    uploadBuffer.size        = uploadDesc.size;
    uploadBuffer.initial     = CopyBufferState::COMMON;
    uploadBuffer.final       = CopyBufferState::COPY_SOURCE;
    uploadBuffer.initialized = true;
    data.buffers.push_back(uploadBuffer);

    FrameGraphBuffer readbackBuffer;
    readbackBuffer.buffer  = readback;
    readbackBuffer.usage   = readbackDesc.usage;
    readbackBuffer.size    = readbackDesc.size;
    readbackBuffer.initial = CopyBufferState::COMMON;
    readbackBuffer.final   = CopyBufferState::HOST_READ;
    data.buffers.push_back(readbackBuffer);

    FrameGraphImage sourceImage;
    sourceImage.image      = source;
    sourceImage.descriptor = sourceDesc;
    sourceImage.initial    = ImageLayout::UNDEFINED;
    sourceImage.final      = ImageLayout::SHADER_READ_ONLY;
    data.images.push_back(sourceImage);

    FrameGraphImage colorImage;
    colorImage.image      = color;
    colorImage.descriptor = colorDesc;
    colorImage.initial    = ImageLayout::UNDEFINED;
    colorImage.final      = ImageLayout::TRANSFER_SRC;
    data.images.push_back(colorImage);

    BufferImageCopyPass uploadPass;
    uploadPass.buffer                 = GraphBufferHandle{kGraphId, 0};
    uploadPass.image                  = GraphImageHandle{kGraphId, 0};
    uploadPass.direction              = ImageCopyDirection::BUFFER_TO_IMAGE;
    uploadPass.region.imageExtent     = {texSize, texSize, 1};
    uploadPass.region.subRange.layers = 1;
    data.passes.push_back(uploadPass);

    const char      *samplingFragment = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct VOut { float4 position [[position]]; };
vertex VOut VSMain(uint vid [[vertex_id]]) {
    const float2 positions[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };
    VOut out;
    out.position = float4(positions[vid], 0.0, 1.0);
    return out;
}
fragment float4 FSMain(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler sam [[sampler(0)]]) {
    return tex.sample(sam, float2(0.5, 0.5));
}
)MSL";
    ShaderReflection samplingReflection;
    ShaderResource   sampledResource;
    sampledResource.name               = "tex";
    sampledResource.type               = ShaderResourceType::SAMPLED_IMAGE;
    sampledResource.set                = 0;
    sampledResource.binding            = 0;
    sampledResource.count              = 1;
    sampledResource.texture.dimension  = ShaderTextureDimension::D2;
    sampledResource.texture.scalarType = ShaderScalarType::FLOAT;
    sampledResource.texture.components = 4;
    samplingReflection.resources.push_back(sampledResource);
    ShaderResource samplerResource;
    samplerResource.name    = "sam";
    samplerResource.type    = ShaderResourceType::SAMPLER;
    samplerResource.set     = 0;
    samplerResource.binding = 1;
    samplerResource.count   = 1;
    samplerResource.sampler = ShaderSamplerType::REGULAR;
    samplingReflection.resources.push_back(samplerResource);
    for (auto &resource : samplingReflection.resources)
        resource.stages = ShaderStageFlagBit::FS;
    samplingReflection.nativeBindings = {{0, 0, ShaderStageFlagBit::FS, 0, ShaderNativeCategory::METAL_TEXTURE},
                                         {0, 1, ShaderStageFlagBit::FS, 0, ShaderNativeCategory::METAL_SAMPLER}};

    const auto shader = MakeFullscreenShader(*backend, samplingFragment, &samplingReflection);
    ASSERT_TRUE(shader.IsValid());
    const auto shaderRefl = backend->GetShaderReflection(shader);
    ASSERT_TRUE(shaderRefl);
    RegisterGraphShader(data, *backend, shader);
    RegisterGraphSampler(data, *backend, sampler);

    FrameRasterPass raster;
    raster.color = GraphImageHandle{kGraphId, 1};
    raster.load  = LoadOp::CLEAR;
    raster.clear = ClearValue(0.2f, 0.4f, 0.8f, 1.0f);
    RasterDraw draw;
    draw.shader  = shader;
    draw.command = {3, 1, 0, 0};
    RasterBindingDraft bindings;
    bindings.images.push_back(RasterImageBinding{0, 0, GraphImageHandle{kGraphId, 0}, RasterImageView{}});
    bindings.samplers.push_back(RasterSamplerBinding{0, 1, sampler});
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, *shaderRefl, std::move(bindings))));
    raster.draws.push_back(draw);
    data.passes.push_back(raster);

    BufferImageCopyPass readbackPass;
    readbackPass.buffer                 = GraphBufferHandle{kGraphId, 1};
    readbackPass.image                  = GraphImageHandle{kGraphId, 1};
    readbackPass.direction              = ImageCopyDirection::IMAGE_TO_BUFFER;
    readbackPass.region.imageExtent     = {kSize, kSize, 1};
    readbackPass.region.subRange.layers = 1;
    data.passes.push_back(readbackPass);
    data.exports.push_back(GraphBufferExport{GraphBufferHandle{kGraphId, 1}, 0, readbackDesc.size});

    auto graph = std::make_shared<const FrozenFrameGraph>(kGraphId, std::move(data));
    auto begun = backend->BeginFrameSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(begun));
    auto compiled = backend->CompileFrame(std::get<BackendFrameSlot>(begun), graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto dispatched = backend->DispatchEncode(plan);
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto collected = backend->TryCollectEncode(std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto                 recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    std::vector<uint8_t> pixels;
    ASSERT_TRUE(SubmitAndReadback(*backend, recorded, readback, readbackDesc.size, pixels));
    EXPECT_EQ(pixels[0], 0);
    EXPECT_EQ(pixels[1], 255);
    EXPECT_EQ(pixels[2], 0);
    EXPECT_EQ(pixels[3], 255);
}

#endif
