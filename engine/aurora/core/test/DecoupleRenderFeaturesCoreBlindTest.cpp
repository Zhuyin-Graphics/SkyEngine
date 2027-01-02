#include "FrameOrchestrator.h"
#include "ShaderArtifactTest.h"

#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/SceneMedium.h>
#include <aurora/renderer/SceneMediumLayout.h>
#include <aurora/renderer/StagedPersistentBuffer.h>
#include <aurora/renderer/ViewportWorldBindingTracker.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderTechnique.h>
#include <common/MockRenderBackend.h>
#include <core/file/FileSystem.h>
#include <core/math/Vector3.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    // Mock build context exposing protected MakePersistentBuffer and frame-commit tracking.
    class MockStagedBuildContext final : public FrameGraphBuildContext {
    public:
        MockStagedBuildContext()
        {
            prepared        = std::make_shared<PreparedFrame>();
            inputs.prepared = prepared;
        }

        void SetFrame(uint64_t sequence, uint64_t graph)
        {
            if (prepared) {
                prepared->packetSequence = sequence;
            }
            graphId = graph;
        }

        void ClearPrepared()
        {
            prepared.reset();
            inputs.prepared.reset();
        }

        void NotifyFrameCommitted()
        {
            for (const uint32_t handleIdx : pendingCopiedHandles) {
                committedHandles.insert(handleIdx);
            }
            pendingCopiedHandles.clear();
        }

        void NotifyFrameDiscarded()
        {
            pendingCopiedHandles.clear();
        }

        const FrameBuildInputs &GetInputs() const override
        {
            return inputs;
        }

        uint64_t GetGraphId() const noexcept override
        {
            return graphId;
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
            return FrameError{FrameErrorCode::UNSUPPORTED, "unused"};
        }

        std::variant<FrameError, SamplerHandle> CreateSampler(const Sampler::Descriptor &) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED, "unused"};
        }

        std::variant<FrameError, RasterBufferRange> Upload(std::span<const std::byte> bytes, BufferUsageFlags usage, uint64_t = 0) override
        {
            if (nextUploadError) {
                auto err = std::move(*nextUploadError);
                nextUploadError.reset();
                return err;
            }
            uploads.push_back({usage, bytes.size()});
            return RasterBufferRange{{graphId, nextGraphIndex++}, 0u, bytes.size()};
        }

        std::variant<FrameError, RasterUniformBinding>
        WriteUniform(uint32_t set, uint32_t binding, std::span<const std::byte> bytes, ShaderResourceType) override
        {
            return RasterUniformBinding{set, binding, {{graphId, nextGraphIndex++}, 0u, bytes.size()}, 0u};
        }

        std::variant<FrameError, GraphBufferHandle> CreateBuffer(const Buffer::Descriptor &) override
        {
            return GraphBufferHandle{graphId, nextGraphIndex++};
        }

        std::variant<FrameError, GraphImageHandle> CreateImage(const Image::Descriptor &) override
        {
            return GraphImageHandle{graphId, nextGraphIndex++};
        }

        std::variant<FrameError, FramePersistentBuffer> CreatePersistentBuffer(const Buffer::Descriptor &desc) override
        {
            if (nextCreateError) {
                auto err = std::move(*nextCreateError);
                nextCreateError.reset();
                return err;
            }
            const BufferHandle handle{nextBufferId++, 1u};
            createdDescs.push_back(desc);
            createdHandles.push_back(handle);
            return MakePersistentBuffer(handle, desc);
        }

        std::variant<FrameError, FrameImportedBuffer>
        ImportPersistentBuffer(const FramePersistentBuffer &buffer, CopyBufferState finalState) override
        {
            if (nextImportError) {
                auto err = std::move(*nextImportError);
                nextImportError.reset();
                return err;
            }
            if (!buffer.IsValid()) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid persistent buffer"};
            }
            const GraphBufferHandle graphHandle{graphId, nextGraphIndex++};
            importStates.push_back(finalState);
            importedHandles.push_back(buffer.GetHandle());
            graphToBackend[graphHandle.index] = buffer.GetHandle().index;
            const bool initialized            = committedHandles.contains(buffer.GetHandle().index);
            return FrameImportedBuffer{graphHandle, initialized};
        }

        FrameOperationResult Copy(BufferCopyPass pass) override
        {
            if (nextCopyError) {
                auto err = std::move(*nextCopyError);
                nextCopyError.reset();
                return err;
            }
            if (const auto it = graphToBackend.find(pass.destination.index); it != graphToBackend.end()) {
                pendingCopiedHandles.insert(it->second);
            }
            copies.push_back(std::move(pass));
            return FrameOperationComplete{};
        }

        FrameOperationResult Copy(BufferImageCopyPass) override
        {
            return FrameOperationComplete{};
        }

        FrameOperationResult Raster(FrameRasterPass) override
        {
            return FrameOperationComplete{};
        }

        FrameOperationResult Compute(FrameComputePass) override
        {
            return FrameOperationComplete{};
        }

        FrameOperationResult ClearImage(ClearImagePass) override
        {
            return FrameOperationComplete{};
        }

        FrameOperationResult Export(GraphBufferExport) override
        {
            return FrameOperationComplete{};
        }

        FrameOperationResult Export(GraphImageHandle) override
        {
            return FrameOperationComplete{};
        }

        std::shared_ptr<PreparedFrame>                   prepared;
        FrameBuildInputs                                 inputs;
        uint64_t                                         graphId        = 1u;
        uint32_t                                         nextBufferId   = 100u;
        uint32_t                                         nextGraphIndex = 1u;
        std::optional<FrameError>                        nextCreateError;
        std::optional<FrameError>                        nextImportError;
        std::optional<FrameError>                        nextUploadError;
        std::optional<FrameError>                        nextCopyError;
        std::vector<Buffer::Descriptor>                  createdDescs;
        std::vector<BufferHandle>                        createdHandles;
        std::vector<CopyBufferState>                     importStates;
        std::vector<BufferHandle>                        importedHandles;
        std::vector<std::pair<BufferUsageFlags, size_t>> uploads;
        std::vector<BufferCopyPass>                      copies;
        std::unordered_map<uint32_t, uint32_t>           graphToBackend;
        std::unordered_set<uint32_t>                     pendingCopiedHandles;
        std::unordered_set<uint32_t>                     committedHandles;
    };

    std::vector<std::byte> MakePayloadBytes(size_t count, uint8_t seed)
    {
        std::vector<std::byte> out(count);
        for (size_t i = 0u; i < count; ++i) {
            out[i] = static_cast<std::byte>((seed + i) & 0xFFu);
        }
        return out;
    }

    class ScopedCompilerRegistration {
    public:
        explicit ScopedCompilerRegistration(IShaderCompiler *compiler) : previous(ShaderCompilerFactory::Get().GetCompiler())
        {
            ShaderCompilerFactory::Get().Register(compiler);
        }
        ~ScopedCompilerRegistration()
        {
            ShaderCompilerFactory::Get().Register(previous);
        }

    private:
        IShaderCompiler *previous = nullptr;
    };

    class SelectiveFailCompiler final : public test::TestShaderCompiler {
    public:
        std::unordered_set<std::string> failPaths;

        bool Compile(const ShaderCompileDesc &desc, ShaderCompileResult &out) override
        {
            if (failPaths.contains(desc.sourcePath)) {
                out.errorInfo = "Injected compile failure for " + desc.sourcePath;
                return false;
            }
            return test::TestShaderCompiler::Compile(desc, out);
        }
    };

    class MockPrepareContext final : public FrameFeaturePrepareContext {
    public:
        RendererInfo GetRendererInfo() const override
        {
            return info;
        }

        const FrameBuildInputs &GetInputs() const override
        {
            return inputs;
        }

        std::variant<FrameError, ShaderHandle> CreateShader(const RenderTechniqueData &) override
        {
            ++createCalls;
            if (failCreateAtCall != 0u && createCalls == failCreateAtCall) {
                return failCreateError;
            }
            const ShaderHandle handle{nextShaderId++, 1u};
            createdHandles.push_back(handle);
            liveHandles.insert(handle.index);
            return handle;
        }

        FrameOperationResult DestroyShader(ShaderHandle handle) override
        {
            destroyedHandles.push_back(handle);
            liveHandles.erase(handle.index);
            return FrameOperationComplete{};
        }

        RendererInfo                 info{API::VULKAN, 2u, 1u, 1u};
        FrameBuildInputs             inputs;
        uint32_t                     nextShaderId     = 50u;
        uint32_t                     createCalls      = 0u;
        uint32_t                     failCreateAtCall = 0u;
        FrameError                   failCreateError{FrameErrorCode::OUT_OF_MEMORY, "Injected CreateShader OOM"};
        std::vector<ShaderHandle>    createdHandles;
        std::vector<ShaderHandle>    destroyedHandles;
        std::unordered_set<uint32_t> liveHandles;
    };

    ShaderTechnique MakeComputeTechnique(const char *path)
    {
        ShaderTechnique tech;
        tech.compute.relativePath = path;
        tech.compute.entry        = "CSMain";
        return tech;
    }

    PreparedViewData MakePreparedView(ViewId id, SceneId scene, ViewportId output)
    {
        PreparedViewData view;
        view.id          = id;
        view.view.scene  = scene;
        view.view.output = output;
        return view;
    }

    std::vector<RendererEvent> DrainEvents(FrameOrchestrator &orch)
    {
        std::vector<RendererEvent>    out;
        std::array<RendererEvent, 16> buf;
        for (;;) {
            const size_t n = orch.PollEvents(buf);
            if (n == 0u) {
                break;
            }
            for (size_t i = 0u; i < n; ++i) {
                out.push_back(std::move(buf[i]));
            }
        }
        return out;
    }

    template <typename Pred>
    bool WaitUntil(Pred &&pred, std::chrono::milliseconds timeout = std::chrono::milliseconds(4000))
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            if (pred()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return pred();
    }

    // Minimal scene feature that clears its output without touching any scene extensions.
    class MinimalClearSceneFeature final : public IFrameGraphFeature {
    public:
        Name GetName() const override
        {
            return Name("scene");
        }
        bool SupportsSceneExtensions() const override
        {
            return true;
        }
        FrameOperationResult BuildView(FrameGraphBuildContext &ctx, const PreparedViewData &view) override
        {
            const auto out = ctx.GetOutput(view.view.output);
            if (!out) {
                return FrameOperationComplete{};
            }
            ClearImagePass clear;
            clear.image        = out->color;
            clear.color        = ClearValue(0.1f, 0.2f, 0.3f, 1.f);
            clear.profileLabel = "blind.clear";
            if (auto res = ctx.ClearImage(clear); std::holds_alternative<FrameError>(res)) {
                return res;
            }
            return ctx.Export(out->color);
        }
        FrameOperationResult BuildFrame(FrameGraphBuildContext &, const FrameExtensionPayload &) override
        {
            return FrameOperationComplete{};
        }
    };

    class IdleLifecycleContributor final : public IRenderStageContributor {
    public:
        explicit IdleLifecycleContributor(Name n) : name(n) {}

        Name GetName() const override
        {
            return name;
        }
        RenderStageMask GetStageMask() const override
        {
            return StageBit(RenderStage::SKY_AND_MEDIUM);
        }
        std::optional<RendererError> Validate(const FrameExtensionPayload &) const override
        {
            return {};
        }
        FrameOperationResult
        OnBuildStage(RenderStage, FrameGraphBuildContext &, const SceneStageViewContext &, const FrameExtensionPayload &) override
        {
            ++buildStageCalls;
            return FrameOperationComplete{};
        }
        void OnFrameCommitted(uint64_t sequence) override
        {
            std::lock_guard lock(mutex);
            committedSequences.push_back(sequence);
        }
        void OnFrameDiscarded(uint64_t sequence) override
        {
            std::lock_guard lock(mutex);
            discardedSequences.push_back(sequence);
        }
        void OnViewDestroyed(ViewId view) override
        {
            std::lock_guard lock(mutex);
            destroyedViews.push_back(view);
        }
        void OnSceneDestroyed(SceneId scene) override
        {
            std::lock_guard lock(mutex);
            destroyedScenes.push_back(scene);
        }
        void OnRetired() override
        {
            ++retiredCalls;
        }

        bool HasCommitted(uint64_t seq) const
        {
            std::lock_guard lock(mutex);
            return std::find(committedSequences.begin(), committedSequences.end(), seq) != committedSequences.end();
        }
        bool HasDiscarded(uint64_t seq) const
        {
            std::lock_guard lock(mutex);
            return std::find(discardedSequences.begin(), discardedSequences.end(), seq) != discardedSequences.end();
        }
        bool HasDestroyedView(ViewId id) const
        {
            std::lock_guard lock(mutex);
            return std::find(destroyedViews.begin(), destroyedViews.end(), id) != destroyedViews.end();
        }
        bool HasDestroyedScene(SceneId id) const
        {
            std::lock_guard lock(mutex);
            return std::find(destroyedScenes.begin(), destroyedScenes.end(), id) != destroyedScenes.end();
        }

        Name                  name;
        std::atomic<uint32_t> buildStageCalls{0u};
        std::atomic<uint32_t> retiredCalls{0u};
        mutable std::mutex    mutex;
        std::vector<uint64_t> committedSequences;
        std::vector<uint64_t> discardedSequences;
        std::vector<ViewId>   destroyedViews;
        std::vector<SceneId>  destroyedScenes;
    };

    class MediumProviderContributor final : public IRenderStageContributor, public ISceneMediumProvider {
    public:
        const void *QueryExtensionInterface(SceneExtensionTypeId interfaceId) const noexcept override
        {
            if (interfaceId == SCENE_MEDIUM_PROVIDER_INTERFACE) {
                return static_cast<const ISceneMediumProvider *>(this);
            }
            return nullptr;
        }
        Name GetName() const override
        {
            return Name("test.medium");
        }
        RenderStageMask GetStageMask() const override
        {
            return StageBit(RenderStage::SKY_AND_MEDIUM);
        }
        std::optional<RendererError> Validate(const FrameExtensionPayload &) const override
        {
            return {};
        }
        FrameOperationResult
        OnBuildStage(RenderStage, FrameGraphBuildContext &, const SceneStageViewContext &, const FrameExtensionPayload &) override
        {
            return FrameOperationComplete{};
        }
        std::variant<RendererError, std::optional<SceneHeightFog>> DescribeMedium(const FrameExtensionPayload &) const override
        {
            SceneHeightFog fog;
            fog.extinction = 0.01f;
            return std::optional<SceneHeightFog>{fog};
        }
    };

} // namespace

// ---------------------------------------------------------------------------
// 1. StagedPersistentBuffer
// ---------------------------------------------------------------------------

TEST(DecoupleStagedPersistentBufferBlindTest, RejectsEmptyDataZeroUsageAndPreAllocationImport)
{
    MockStagedBuildContext ctx;
    StagedPersistentBuffer buf;

    EXPECT_FALSE(buf.IsValid());
    EXPECT_FALSE(buf.IsCommitted());
    EXPECT_EQ(buf.Capacity(), 0u);
    EXPECT_EQ(buf.ValidBytes(), 0u);
    EXPECT_EQ(buf.ContentHash(), 0u);
    EXPECT_FALSE(buf.Buffer().IsValid());

    const auto preImport = buf.ImportExisting(ctx, CopyBufferState::SHADER_READ);
    ASSERT_TRUE(std::holds_alternative<FrameError>(preImport));
    EXPECT_EQ(std::get<FrameError>(preImport).code, FrameErrorCode::INVALID_STATE);

    StagedPersistentBuffer::UploadDesc validDesc;
    validDesc.usage = BufferUsageFlagBit::VERTEX;
    const auto emptyRes = buf.EnsureUploaded(ctx, {}, validDesc, UINT64_C(1));
    ASSERT_TRUE(std::holds_alternative<FrameError>(emptyRes));
    EXPECT_EQ(std::get<FrameError>(emptyRes).code, FrameErrorCode::INVALID_ARGUMENT);
    EXPECT_TRUE(ctx.createdDescs.empty());
    EXPECT_TRUE(ctx.uploads.empty());
    EXPECT_TRUE(ctx.copies.empty());
    EXPECT_FALSE(buf.IsValid());

    const auto bytes = MakePayloadBytes(32u, 1u);
    StagedPersistentBuffer::UploadDesc zeroUsageDesc;
    zeroUsageDesc.usage = BufferUsageFlags{};
    const auto zeroUsageRes = buf.EnsureUploaded(ctx, bytes, zeroUsageDesc, UINT64_C(2));
    ASSERT_TRUE(std::holds_alternative<FrameError>(zeroUsageRes));
    EXPECT_EQ(std::get<FrameError>(zeroUsageRes).code, FrameErrorCode::INVALID_ARGUMENT);
    EXPECT_TRUE(ctx.createdDescs.empty());
    EXPECT_FALSE(buf.IsValid());
}

TEST(DecoupleStagedPersistentBufferBlindTest, AllocatesGpuOnlyAlignedBufferWithTransferDstAndMinCapacity)
{
    MockStagedBuildContext ctx;
    ctx.SetFrame(1u, 10u);

    {
        StagedPersistentBuffer             buf;
        StagedPersistentBuffer::UploadDesc desc;
        desc.usage         = BufferUsageFlagBit::VERTEX;
        desc.alignCapacity = 256u;
        desc.minCapacity   = 0u;
        desc.debugName     = "blind.vb";
        desc.copyLabel     = "blind.vb.copy";
        const auto data    = MakePayloadBytes(100u, 3u);
        const auto res     = buf.EnsureUploaded(ctx, data, desc, UINT64_C(0x1111));
        ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(res));
        ASSERT_EQ(ctx.createdDescs.size(), 1u);
        EXPECT_EQ(ctx.createdDescs[0].memory, MemoryType::GPU_ONLY);
        EXPECT_TRUE(ctx.createdDescs[0].usage.TestBit(BufferUsageFlagBit::VERTEX));
        EXPECT_TRUE(ctx.createdDescs[0].usage.TestBit(BufferUsageFlagBit::TRANSFER_DST));
        EXPECT_EQ(ctx.createdDescs[0].size, 256u);
        EXPECT_TRUE(buf.IsValid());
        EXPECT_FALSE(buf.IsCommitted());
        EXPECT_EQ(buf.Capacity(), 256u);
        EXPECT_EQ(buf.ValidBytes(), 100u);
        ASSERT_EQ(ctx.uploads.size(), 1u);
        EXPECT_EQ(ctx.uploads[0].second, 100u);
        ASSERT_EQ(ctx.copies.size(), 1u);
        EXPECT_EQ(ctx.copies[0].size, 100u);
        EXPECT_EQ(ctx.copies[0].profileLabel, "blind.vb.copy");
    }

    {
        StagedPersistentBuffer             buf;
        StagedPersistentBuffer::UploadDesc desc;
        desc.usage         = BufferUsageFlagBit::STORAGE;
        desc.alignCapacity = 256u;
        desc.minCapacity   = 512u;
        const auto data    = MakePayloadBytes(100u, 4u);
        ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, data, desc, UINT64_C(0x2222))));
        EXPECT_EQ(buf.Capacity(), 512u);
        EXPECT_EQ(ctx.createdDescs.back().size, 512u);
    }

    {
        StagedPersistentBuffer             buf;
        StagedPersistentBuffer::UploadDesc desc;
        desc.usage         = BufferUsageFlagBit::INDEX;
        desc.alignCapacity = 64u;
        desc.minCapacity   = 0u;
        const auto data    = MakePayloadBytes(300u, 5u);
        ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, data, desc, UINT64_C(0x3333))));
        EXPECT_EQ(buf.Capacity(), 320u);
    }

    {
        StagedPersistentBuffer             buf;
        StagedPersistentBuffer::UploadDesc desc;
        desc.usage         = BufferUsageFlagBit::VERTEX;
        desc.alignCapacity = 0u;
        desc.minCapacity   = 0u;
        const auto data    = MakePayloadBytes(100u, 6u);
        ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, data, desc, UINT64_C(0x4444))));
        EXPECT_EQ(buf.Capacity(), 100u);
    }
}

TEST(DecoupleStagedPersistentBufferBlindTest, FirstFrameDiscardTriggersReuploadAndCommitEnablesReuse)
{
    MockStagedBuildContext             ctx;
    StagedPersistentBuffer             buf;
    StagedPersistentBuffer::UploadDesc desc;
    desc.usage      = BufferUsageFlagBit::VERTEX;
    desc.finalState = CopyBufferState::RASTER_READ;
    const auto     data = MakePayloadBytes(64u, 7u);
    const uint64_t h1   = UINT64_C(0xA1A2A3A4A5A6A7A8);

    // Frame 1: upload without committing, then discard.
    ctx.SetFrame(1u, 101u);
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, data, desc, h1)));
    EXPECT_FALSE(buf.IsCommitted());
    EXPECT_EQ(buf.ValidBytes(), 64u);
    EXPECT_EQ(ctx.createdDescs.size(), 1u);
    EXPECT_EQ(ctx.uploads.size(), 1u);
    EXPECT_EQ(ctx.copies.size(), 1u);

    buf.OnFrameDiscarded(1u);
    ctx.NotifyFrameDiscarded();
    EXPECT_FALSE(buf.IsCommitted());
    EXPECT_TRUE(buf.IsDirty());
    EXPECT_EQ(buf.ValidBytes(), 0u);
    EXPECT_EQ(buf.ContentHash(), 0u);

    // Frame 2: identical hash and bytes must re-upload without reallocating buffer.
    ctx.SetFrame(2u, 102u);
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, data, desc, h1)));
    EXPECT_EQ(ctx.createdDescs.size(), 1u);
    EXPECT_EQ(ctx.uploads.size(), 2u);
    EXPECT_EQ(ctx.copies.size(), 2u);
    EXPECT_FALSE(buf.IsCommitted());

    buf.OnFrameCommitted(2u);
    ctx.NotifyFrameCommitted();
    EXPECT_TRUE(buf.IsCommitted());
    EXPECT_FALSE(buf.IsDirty());
    EXPECT_EQ(buf.ValidBytes(), 64u);
    EXPECT_EQ(buf.ContentHash(), h1);

    // Frame 3: identical hash and clean state must import with zero upload/copy.
    ctx.SetFrame(3u, 103u);
    const auto reuseRes = buf.EnsureUploaded(ctx, data, desc, h1);
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(reuseRes));
    EXPECT_EQ(ctx.uploads.size(), 2u);
    EXPECT_EQ(ctx.copies.size(), 2u);
    EXPECT_EQ(ctx.importStates.back(), CopyBufferState::RASTER_READ);

    // ImportExisting succeeds on a new graph with explicit state and zero upload/copy.
    ctx.SetFrame(4u, 104u);
    const auto impRes = buf.ImportExisting(ctx, CopyBufferState::SHADER_READ);
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(impRes));
    EXPECT_EQ(ctx.uploads.size(), 2u);
    EXPECT_EQ(ctx.copies.size(), 2u);
    EXPECT_EQ(ctx.importStates.back(), CopyBufferState::SHADER_READ);
}

TEST(DecoupleStagedPersistentBufferBlindTest, MultiViewDedupWithinSameFrameAndChangeInvalidation)
{
    MockStagedBuildContext             ctx;
    StagedPersistentBuffer             buf;
    StagedPersistentBuffer::UploadDesc desc;
    desc.usage = BufferUsageFlagBit::STORAGE;
    const auto     dataA = MakePayloadBytes(64u, 10u);
    const auto     dataB = MakePayloadBytes(80u, 20u);
    const uint64_t h1    = UINT64_C(0x1001);
    const uint64_t h2    = UINT64_C(0x2002);

    ctx.SetFrame(10u, 200u);
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, dataA, desc, h1)));
    EXPECT_EQ(ctx.uploads.size(), 1u);
    EXPECT_EQ(ctx.copies.size(), 1u);

    // Second view same frame, same size and hash: dedup skips upload and copy.
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, dataA, desc, h1)));
    EXPECT_EQ(ctx.uploads.size(), 1u);
    EXPECT_EQ(ctx.copies.size(), 1u);

    // Same frame, same size, zero contentHash: dedup still applies.
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, dataA, desc, 0u)));
    EXPECT_EQ(ctx.uploads.size(), 1u);
    EXPECT_EQ(ctx.copies.size(), 1u);

    // Different contentHash in same frame must re-upload.
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, dataA, desc, h2)));
    EXPECT_EQ(ctx.uploads.size(), 2u);
    EXPECT_EQ(ctx.copies.size(), 2u);

    // Different size in same frame must re-upload.
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, dataB, desc, h2)));
    EXPECT_EQ(ctx.uploads.size(), 3u);
    EXPECT_EQ(ctx.copies.size(), 3u);

    // Dedup via graphId when prepared sequence is unavailable (frameSeq == 0).
    StagedPersistentBuffer bufGraphOnly;
    ctx.ClearPrepared();
    ctx.graphId = 777u;
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(bufGraphOnly.EnsureUploaded(ctx, dataA, desc, h1)));
    const size_t uploadsAfterFirst = ctx.uploads.size();
    const size_t copiesAfterFirst  = ctx.copies.size();
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(bufGraphOnly.EnsureUploaded(ctx, dataA, desc, h1)));
    EXPECT_EQ(ctx.uploads.size(), uploadsAfterFirst);
    EXPECT_EQ(ctx.copies.size(), copiesAfterFirst);
}

TEST(DecoupleStagedPersistentBufferBlindTest, MidLifecycleDiscardPreservesLastCommittedAndForcesReupload)
{
    MockStagedBuildContext             ctx;
    StagedPersistentBuffer             buf;
    StagedPersistentBuffer::UploadDesc desc;
    desc.usage = BufferUsageFlagBit::STORAGE;
    const auto     v1 = MakePayloadBytes(64u, 1u);
    const auto     v2 = MakePayloadBytes(96u, 2u);
    const uint64_t h1 = UINT64_C(0xAAAA1111);
    const uint64_t h2 = UINT64_C(0xBBBB2222);

    ctx.SetFrame(1u, 1u);
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, v1, desc, h1)));
    buf.OnFrameCommitted(1u);
    ctx.NotifyFrameCommitted();
    EXPECT_TRUE(buf.IsCommitted());
    EXPECT_FALSE(buf.IsDirty());
    EXPECT_EQ(buf.ValidBytes(), 64u);
    EXPECT_EQ(buf.ContentHash(), h1);

    // Frame 2 uploads V2 then discards.
    ctx.SetFrame(2u, 2u);
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, v2, desc, h2)));
    EXPECT_EQ(buf.ValidBytes(), 96u);
    EXPECT_EQ(ctx.uploads.size(), 2u);
    EXPECT_EQ(ctx.copies.size(), 2u);

    buf.OnFrameDiscarded(2u);
    ctx.NotifyFrameDiscarded();
    EXPECT_TRUE(buf.IsCommitted());
    EXPECT_TRUE(buf.IsDirty());
    EXPECT_EQ(buf.ValidBytes(), 64u);
    EXPECT_EQ(buf.ContentHash(), h1);

    // Frame 3 requesting V2 (h2) MUST re-upload.
    ctx.SetFrame(3u, 3u);
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, v2, desc, h2)));
    EXPECT_EQ(ctx.uploads.size(), 3u);
    EXPECT_EQ(ctx.copies.size(), 3u);
    buf.OnFrameCommitted(3u);
    ctx.NotifyFrameCommitted();
    EXPECT_TRUE(buf.IsCommitted());
    EXPECT_FALSE(buf.IsDirty());
    EXPECT_EQ(buf.ValidBytes(), 96u);
    EXPECT_EQ(buf.ContentHash(), h2);

    // Frame 4 with V2 steady state skips upload/copy.
    ctx.SetFrame(4u, 4u);
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, v2, desc, h2)));
    EXPECT_EQ(ctx.uploads.size(), 3u);
    EXPECT_EQ(ctx.copies.size(), 3u);
}

TEST(DecoupleStagedPersistentBufferBlindTest, SequenceMismatchDoesNotCancelOrPrematurelyCommitPendingUpload)
{
    MockStagedBuildContext             ctx;
    StagedPersistentBuffer             buf;
    StagedPersistentBuffer::UploadDesc desc;
    desc.usage = BufferUsageFlagBit::VERTEX;
    const auto     data = MakePayloadBytes(48u, 5u);
    const uint64_t h1   = UINT64_C(0x5555);

    ctx.SetFrame(10u, 10u);
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, data, desc, h1)));
    EXPECT_FALSE(buf.IsCommitted());
    EXPECT_EQ(buf.ValidBytes(), 48u);

    // Unrelated sequence discards must not cancel pending seq 10.
    buf.OnFrameDiscarded(9u);
    buf.OnFrameDiscarded(11u);
    EXPECT_EQ(buf.ValidBytes(), 48u);
    EXPECT_FALSE(buf.IsCommitted());

    // Older sequence commit must not commit pending seq 10.
    buf.OnFrameCommitted(9u);
    EXPECT_FALSE(buf.IsCommitted());
    EXPECT_EQ(buf.ContentHash(), 0u);

    // Same-frame dedup still recognizes pending seq 10.
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, data, desc, h1)));
    EXPECT_EQ(ctx.uploads.size(), 1u);

    // Commit at sequence >= 10 finalizes the pending upload.
    buf.OnFrameCommitted(12u);
    EXPECT_TRUE(buf.IsCommitted());
    EXPECT_FALSE(buf.IsDirty());
    EXPECT_EQ(buf.ValidBytes(), 48u);
    EXPECT_EQ(buf.ContentHash(), h1);
}

TEST(DecoupleStagedPersistentBufferBlindTest, GrowthStrongErrorSafetyShrinkMarkDirtyAndReset)
{
    MockStagedBuildContext             ctx;
    StagedPersistentBuffer             buf;
    StagedPersistentBuffer::UploadDesc desc;
    desc.usage         = BufferUsageFlagBit::STORAGE;
    desc.alignCapacity = 256u;
    const auto     smallData = MakePayloadBytes(64u, 1u);
    const auto     largeData = MakePayloadBytes(512u, 2u);
    const uint64_t hSmall    = UINT64_C(0x101);
    const uint64_t hLarge    = UINT64_C(0x202);
    const uint64_t hSmall2   = UINT64_C(0x303);

    ctx.SetFrame(1u, 1u);
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, smallData, desc, hSmall)));
    buf.OnFrameCommitted(1u);
    ctx.NotifyFrameCommitted();
    const BufferHandle handleA = buf.Buffer().GetHandle();
    EXPECT_EQ(buf.Capacity(), 256u);

    // Inject allocation failure during growth: prior committed buffer and metadata stay intact.
    ctx.SetFrame(2u, 2u);
    ctx.nextCreateError = FrameError{FrameErrorCode::OUT_OF_MEMORY, "Growth OOM"};
    const auto growFail = buf.EnsureUploaded(ctx, largeData, desc, hLarge);
    ASSERT_TRUE(std::holds_alternative<FrameError>(growFail));
    EXPECT_EQ(std::get<FrameError>(growFail).code, FrameErrorCode::OUT_OF_MEMORY);
    EXPECT_EQ(buf.Buffer().GetHandle(), handleA);
    EXPECT_EQ(buf.Capacity(), 256u);
    EXPECT_TRUE(buf.IsCommitted());
    EXPECT_EQ(buf.ValidBytes(), 64u);
    EXPECT_EQ(buf.ContentHash(), hSmall);

    // Retry growth cleanly allocates new 512B buffer.
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, largeData, desc, hLarge)));
    const BufferHandle handleB = buf.Buffer().GetHandle();
    EXPECT_NE(handleB, handleA);
    EXPECT_EQ(buf.Capacity(), 512u);
    EXPECT_EQ(buf.ValidBytes(), 512u);
    buf.OnFrameCommitted(2u);
    ctx.NotifyFrameCommitted();

    // Smaller upload with allowShrink == false keeps 512B allocation.
    ctx.SetFrame(3u, 3u);
    desc.allowShrink = false;
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, smallData, desc, hSmall2)));
    EXPECT_EQ(buf.Buffer().GetHandle(), handleB);
    EXPECT_EQ(buf.Capacity(), 512u);
    buf.OnFrameCommitted(3u);
    ctx.NotifyFrameCommitted();

    // Smaller upload with allowShrink == true reallocates down to 256B.
    ctx.SetFrame(4u, 4u);
    desc.allowShrink = true;
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, smallData, desc, UINT64_C(0x404))));
    EXPECT_NE(buf.Buffer().GetHandle(), handleB);
    EXPECT_EQ(buf.Capacity(), 256u);
    buf.OnFrameCommitted(4u);
    ctx.NotifyFrameCommitted();

    // MarkDirty forces re-upload even with identical hash.
    const size_t uploadsBeforeDirty = ctx.uploads.size();
    const size_t copiesBeforeDirty  = ctx.copies.size();
    buf.MarkDirty();
    EXPECT_TRUE(buf.IsDirty());
    ctx.SetFrame(5u, 5u);
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(buf.EnsureUploaded(ctx, smallData, desc, UINT64_C(0x404))));
    EXPECT_EQ(ctx.uploads.size(), uploadsBeforeDirty + 1u);
    EXPECT_EQ(ctx.copies.size(), copiesBeforeDirty + 1u);
    buf.OnFrameCommitted(5u);

    // Reset clears all state and makes ImportExisting fail with INVALID_STATE.
    buf.Reset();
    EXPECT_FALSE(buf.IsValid());
    EXPECT_FALSE(buf.IsCommitted());
    EXPECT_EQ(buf.Capacity(), 0u);
    EXPECT_EQ(buf.ValidBytes(), 0u);
    EXPECT_EQ(buf.ContentHash(), 0u);
    EXPECT_FALSE(buf.Buffer().IsValid());
    const auto postResetImport = buf.ImportExisting(ctx);
    ASSERT_TRUE(std::holds_alternative<FrameError>(postResetImport));
    EXPECT_EQ(std::get<FrameError>(postResetImport).code, FrameErrorCode::INVALID_STATE);
}

TEST(DecoupleStagedPersistentBufferBlindTest, UploadAndCopyFailuresLeaveBufferDirtyAndRetryable)
{
    MockStagedBuildContext             ctx;
    StagedPersistentBuffer             buf;
    StagedPersistentBuffer::UploadDesc desc;
    desc.usage = BufferUsageFlagBit::VERTEX;
    const auto     data = MakePayloadBytes(64u, 9u);
    const uint64_t h1   = UINT64_C(0x9009);

    ctx.SetFrame(1u, 1u);
    ctx.nextUploadError = FrameError{FrameErrorCode::OUT_OF_MEMORY, "Upload ring full"};
    const auto uploadFail = buf.EnsureUploaded(ctx, data, desc, h1);
    ASSERT_TRUE(std::holds_alternative<FrameError>(uploadFail));
    EXPECT_EQ(std::get<FrameError>(uploadFail).code, FrameErrorCode::OUT_OF_MEMORY);
    EXPECT_FALSE(buf.IsCommitted());
    EXPECT_TRUE(buf.IsDirty());

    ctx.nextCopyError = FrameError{FrameErrorCode::INVALID_STATE, "Copy failed"};
    const auto copyFail = buf.EnsureUploaded(ctx, data, desc, h1);
    ASSERT_TRUE(std::holds_alternative<FrameError>(copyFail));
    EXPECT_EQ(std::get<FrameError>(copyFail).code, FrameErrorCode::INVALID_STATE);
    EXPECT_FALSE(buf.IsCommitted());
    EXPECT_TRUE(buf.IsDirty());

    // Subsequent retry in the same frame succeeds cleanly.
    const auto okRes = buf.EnsureUploaded(ctx, data, desc, h1);
    ASSERT_TRUE(std::holds_alternative<GraphBufferHandle>(okRes));
    EXPECT_EQ(buf.ValidBytes(), 64u);
    buf.OnFrameCommitted(1u);
    EXPECT_TRUE(buf.IsCommitted());
    EXPECT_FALSE(buf.IsDirty());
    EXPECT_EQ(buf.ContentHash(), h1);
}

// ---------------------------------------------------------------------------
// 2. PrepareShaderBatch
// ---------------------------------------------------------------------------

TEST(DecouplePrepareShaderBatchBlindTest, RejectsNullTargetAndFastNoOpsWhenAllValid)
{
    MockPrepareContext ctx;
    ShaderResources    emptyRes;

    // Empty span is a fast no-op.
    const auto emptySpan = PrepareShaderBatch(ctx, emptyRes, {});
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(emptySpan));
    EXPECT_EQ(ctx.createCalls, 0u);

    // Null target fails with INVALID_ARGUMENT before touching anything.
    ShaderHandle                          h1;
    std::array<ShaderBatchEntry, 2>       badEntries = {{
        {MakeComputeTechnique("batch_null_0.slang"), &h1, true},
        {MakeComputeTechnique("batch_null_1.slang"), nullptr, true},
    }};
    const auto nullRes = PrepareShaderBatch(ctx, emptyRes, badEntries);
    ASSERT_TRUE(std::holds_alternative<FrameError>(nullRes));
    EXPECT_EQ(std::get<FrameError>(nullRes).code, FrameErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(ctx.createCalls, 0u);
    EXPECT_FALSE(h1.IsValid());

    // All targets already valid -> fast no-op even with missing shader sources.
    ShaderHandle                    preA{10u, 1u};
    ShaderHandle                    preB{11u, 1u};
    std::array<ShaderBatchEntry, 2> validEntries = {{
        {MakeComputeTechnique("never_compiled_a.slang"), &preA, true},
        {MakeComputeTechnique("never_compiled_b.slang"), &preB, true},
    }};
    const auto noopRes = PrepareShaderBatch(ctx, emptyRes, validEntries);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(noopRes));
    EXPECT_EQ(ctx.createCalls, 0u);
    EXPECT_TRUE(ctx.destroyedHandles.empty());
    EXPECT_EQ(preA, (ShaderHandle{10u, 1u}));
    EXPECT_EQ(preB, (ShaderHandle{11u, 1u}));
}

TEST(DecouplePrepareShaderBatchBlindTest, ValidatesResourceModeAndMissingProvidersForRequiredVsOptional)
{
    MockPrepareContext ctx;
    ShaderHandle       reqTarget;
    ShaderHandle       optTarget;

    // Invalid ShaderResourceMode::END -> INVALID_ARGUMENT.
    {
        ShaderResources badMode;
        badMode.mode = ShaderResourceMode::END;
        std::array<ShaderBatchEntry, 1> entries = {{{MakeComputeTechnique("mode_end.slang"), &reqTarget, true}}};
        const auto                      res     = PrepareShaderBatch(ctx, badMode, entries);
        ASSERT_TRUE(std::holds_alternative<FrameError>(res));
        EXPECT_EQ(std::get<FrameError>(res).code, FrameErrorCode::INVALID_ARGUMENT);
        EXPECT_EQ(ctx.createCalls, 0u);
    }

    // DEVELOPMENT with null sources + required entry -> INVALID_STATE.
    {
        ShaderResources missingDev;
        missingDev.mode = ShaderResourceMode::DEVELOPMENT;
        std::array<ShaderBatchEntry, 1> entries = {{{MakeComputeTechnique("dev_null.slang"), &reqTarget, true}}};
        const auto                      res     = PrepareShaderBatch(ctx, missingDev, entries);
        ASSERT_TRUE(std::holds_alternative<FrameError>(res));
        EXPECT_EQ(std::get<FrameError>(res).code, FrameErrorCode::INVALID_STATE);
        EXPECT_EQ(ctx.createCalls, 0u);
    }

    // PRODUCTS with null products + required entry -> INVALID_STATE.
    {
        ShaderResources missingProd;
        missingProd.mode = ShaderResourceMode::PRODUCTS;
        std::array<ShaderBatchEntry, 1> entries = {{{MakeComputeTechnique("prod_null.slang"), &reqTarget, true}}};
        const auto                      res     = PrepareShaderBatch(ctx, missingProd, entries);
        ASSERT_TRUE(std::holds_alternative<FrameError>(res));
        EXPECT_EQ(std::get<FrameError>(res).code, FrameErrorCode::INVALID_STATE);
        EXPECT_EQ(ctx.createCalls, 0u);
    }

    // Missing sources/products with ONLY optional entries -> clean skip returning complete.
    {
        ShaderResources missingDev;
        missingDev.mode = ShaderResourceMode::DEVELOPMENT;
        std::array<ShaderBatchEntry, 1> entries = {{{MakeComputeTechnique("opt_only_dev.slang"), &optTarget, false}}};
        const auto                      res     = PrepareShaderBatch(ctx, missingDev, entries);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(res));
        EXPECT_FALSE(optTarget.IsValid());
        EXPECT_EQ(ctx.createCalls, 0u);
    }
    {
        ShaderResources missingProd;
        missingProd.mode = ShaderResourceMode::PRODUCTS;
        std::array<ShaderBatchEntry, 1> entries = {{{MakeComputeTechnique("opt_only_prod.slang"), &optTarget, false}}};
        const auto                      res     = PrepareShaderBatch(ctx, missingProd, entries);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(res));
        EXPECT_FALSE(optTarget.IsValid());
        EXPECT_EQ(ctx.createCalls, 0u);
    }
}

TEST(DecouplePrepareShaderBatchBlindTest, PartialCompileAndCreateFailuresRollBackOnlyNewlyCreatedShaders)
{
    SelectiveFailCompiler           compiler;
    const ScopedCompilerRegistration reg(&compiler);
    compiler.failPaths.insert("blind_batch_fail_compile.slang");

    auto files = std::make_shared<ShaderFileSystem>();
    const auto addCompute = [&](const char *path, const char *src) {
        files->AddVirtualFile(path, src);
        files->AddVirtualFile(std::string(path) + ".json", R"({"entries":["CSMain"],"variants":[]})");
    };
    addCompute("blind_batch_ok1.slang", "// ok1");
    addCompute("blind_batch_ok2.slang", "// ok2");
    addCompute("blind_batch_ok3.slang", "// ok3");
    addCompute("blind_batch_fail_compile.slang", "// fail");

    ShaderResources resources;
    resources.mode    = ShaderResourceMode::DEVELOPMENT;
    resources.sources = files;

    // Case A: Compile failure on 3rd entry rolls back newly created 2nd entry and preserves pre-existing 1st entry.
    {
        MockPrepareContext              ctx;
        ShaderHandle                    preExisting{99u, 1u};
        ShaderHandle                    newlyCreated;
        ShaderHandle                    failedCompile;
        std::array<ShaderBatchEntry, 3> entries = {{
            {MakeComputeTechnique("blind_batch_ok1.slang"), &preExisting, true},
            {MakeComputeTechnique("blind_batch_ok2.slang"), &newlyCreated, true},
            {MakeComputeTechnique("blind_batch_fail_compile.slang"), &failedCompile, true},
        }};
        const auto res = PrepareShaderBatch(ctx, resources, entries);
        ASSERT_TRUE(std::holds_alternative<FrameError>(res));
        EXPECT_EQ(std::get<FrameError>(res).code, FrameErrorCode::COMPILE_FAILED);
        EXPECT_EQ(preExisting, (ShaderHandle{99u, 1u}));
        EXPECT_FALSE(newlyCreated.IsValid());
        EXPECT_FALSE(failedCompile.IsValid());
        ASSERT_EQ(ctx.createdHandles.size(), 1u);
        ASSERT_EQ(ctx.destroyedHandles.size(), 1u);
        EXPECT_EQ(ctx.destroyedHandles[0], ctx.createdHandles[0]);
        EXPECT_TRUE(ctx.liveHandles.empty());
    }

    // Case B: CreateShader failure on 3rd new entry rolls back the 2 newly created entries while keeping pre-existing untouched.
    {
        MockPrepareContext ctx;
        ctx.failCreateAtCall = 3u;
        ShaderHandle preExisting{77u, 1u};
        ShaderHandle newA;
        ShaderHandle newB;
        ShaderHandle failCreate;
        std::array<ShaderBatchEntry, 4> entries = {{
            {MakeComputeTechnique("blind_batch_ok1.slang"), &preExisting, true},
            {MakeComputeTechnique("blind_batch_ok1.slang"), &newA, true},
            {MakeComputeTechnique("blind_batch_ok2.slang"), &newB, true},
            {MakeComputeTechnique("blind_batch_ok3.slang"), &failCreate, true},
        }};
        const auto res = PrepareShaderBatch(ctx, resources, entries);
        ASSERT_TRUE(std::holds_alternative<FrameError>(res));
        EXPECT_EQ(std::get<FrameError>(res).code, FrameErrorCode::OUT_OF_MEMORY);
        EXPECT_EQ(preExisting, (ShaderHandle{77u, 1u}));
        EXPECT_FALSE(newA.IsValid());
        EXPECT_FALSE(newB.IsValid());
        EXPECT_FALSE(failCreate.IsValid());
        ASSERT_EQ(ctx.createdHandles.size(), 2u);
        EXPECT_EQ(ctx.destroyedHandles.size(), 2u);
        EXPECT_TRUE(ctx.liveHandles.empty());
    }
}

TEST(DecouplePrepareShaderBatchBlindTest, OptionalEntryFailuresDoNotFailBatchOrRollBackRequired)
{
    SelectiveFailCompiler           compiler;
    const ScopedCompilerRegistration reg(&compiler);
    compiler.failPaths.insert("blind_opt_fail_compile.slang");

    auto files = std::make_shared<ShaderFileSystem>();
    const auto addCompute = [&](const char *path, const char *src) {
        files->AddVirtualFile(path, src);
        files->AddVirtualFile(std::string(path) + ".json", R"({"entries":["CSMain"],"variants":[]})");
    };
    addCompute("blind_opt_req1.slang", "// req1");
    addCompute("blind_opt_fail_compile.slang", "// opt fail compile");
    addCompute("blind_opt_fail_create.slang", "// opt fail create");
    addCompute("blind_opt_req2.slang", "// req2");

    ShaderResources resources;
    resources.mode    = ShaderResourceMode::DEVELOPMENT;
    resources.sources = files;

    MockPrepareContext ctx;
    // Call 1 = req1 (ok), compile fail on opt1 (no CreateShader call), call 2 = opt2 (fail CreateShader), call 3 = req2 (ok).
    ctx.failCreateAtCall = 2u;

    ShaderHandle req1;
    ShaderHandle optCompileFail;
    ShaderHandle optCreateFail;
    ShaderHandle req2;

    std::array<ShaderBatchEntry, 4> entries = {{
        {MakeComputeTechnique("blind_opt_req1.slang"), &req1, true},
        {MakeComputeTechnique("blind_opt_fail_compile.slang"), &optCompileFail, false},
        {MakeComputeTechnique("blind_opt_fail_create.slang"), &optCreateFail, false},
        {MakeComputeTechnique("blind_opt_req2.slang"), &req2, true},
    }};
    const auto res = PrepareShaderBatch(ctx, resources, entries);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(res));
    EXPECT_TRUE(req1.IsValid());
    EXPECT_FALSE(optCompileFail.IsValid());
    EXPECT_FALSE(optCreateFail.IsValid());
    EXPECT_TRUE(req2.IsValid());
    EXPECT_TRUE(ctx.destroyedHandles.empty());
    EXPECT_EQ(ctx.liveHandles.size(), 2u);
}

// ---------------------------------------------------------------------------
// 3. ResolvePrimaryDirectionalLight, SceneStageViewContext, SceneStageSlotTable, SceneMedium
// ---------------------------------------------------------------------------

TEST(DecoupleStageContextBlindTest, ResolvePrimaryDirectionalLightPhotometricLegacyAndFiltering)
{
    PreparedViewData view;
    const float      nan = std::numeric_limits<float>::quiet_NaN();

    // Non-directional and malformed directional lights must be skipped in order.
    PreparedPointLight pt;
    pt.light.kind      = RenderLightKind::POINT;
    pt.light.intensity = 1000.f;
    view.lights.push_back(pt);

    PreparedPointLight spot;
    spot.light.kind      = RenderLightKind::SPOT;
    spot.light.intensity = 1000.f;
    view.lights.push_back(spot);

    PreparedPointLight zeroInt;
    zeroInt.light.kind      = RenderLightKind::DIRECTIONAL;
    zeroInt.light.intensity = 0.f;
    zeroInt.light.direction = {0.f, -1.f, 0.f};
    view.lights.push_back(zeroInt);

    PreparedPointLight negInt;
    negInt.light.kind      = RenderLightKind::DIRECTIONAL;
    negInt.light.intensity = -10.f;
    negInt.light.direction = {0.f, -1.f, 0.f};
    view.lights.push_back(negInt);

    PreparedPointLight nanInt;
    nanInt.light.kind      = RenderLightKind::DIRECTIONAL;
    nanInt.light.intensity = nan;
    nanInt.light.direction = {0.f, -1.f, 0.f};
    view.lights.push_back(nanInt);

    PreparedPointLight zeroDir;
    zeroDir.light.kind      = RenderLightKind::DIRECTIONAL;
    zeroDir.light.intensity = 5.f;
    zeroDir.light.direction = {0.f, 0.f, 0.f};
    view.lights.push_back(zeroDir);

    PreparedPointLight tinyDir;
    tinyDir.light.kind      = RenderLightKind::DIRECTIONAL;
    tinyDir.light.intensity = 5.f;
    tinyDir.light.direction = {1e-6f, 0.f, 0.f};
    view.lights.push_back(tinyDir);

    PreparedPointLight nanDir;
    nanDir.light.kind      = RenderLightKind::DIRECTIONAL;
    nanDir.light.intensity = 5.f;
    nanDir.light.direction = {nan, -1.f, 0.f};
    view.lights.push_back(nanDir);

    // First valid photometric directional light.
    PreparedPointLight sun;
    sun.light.kind      = RenderLightKind::DIRECTIONAL;
    sun.light.unit      = RenderLightUnit::PHOTOMETRIC;
    sun.light.intensity = 50000.f;
    sun.light.color     = {1.f, 0.9f, 0.8f};
    sun.light.direction = {0.f, -3.f, -4.f};
    view.lights.push_back(sun);

    // Second valid directional light must not override the first.
    PreparedPointLight secondSun;
    secondSun.light.kind      = RenderLightKind::DIRECTIONAL;
    secondSun.light.unit      = RenderLightUnit::LEGACY_RELATIVE;
    secondSun.light.intensity = 99.f;
    secondSun.light.direction = {-1.f, 0.f, 0.f};
    view.lights.push_back(secondSun);

    const ScenePrimaryDirectionalLight resolved = ResolvePrimaryDirectionalLight(view);
    EXPECT_TRUE(resolved.valid);
    EXPECT_NEAR(resolved.directionToLight.x, 0.f, 1e-5f);
    EXPECT_NEAR(resolved.directionToLight.y, 0.6f, 1e-5f);
    EXPECT_NEAR(resolved.directionToLight.z, 0.8f, 1e-5f);
    EXPECT_FLOAT_EQ(resolved.color.x, 1.f);
    EXPECT_FLOAT_EQ(resolved.color.y, 0.9f);
    EXPECT_FLOAT_EQ(resolved.color.z, 0.8f);
    EXPECT_NEAR(resolved.intensity, 50000.f / PHYSICAL_LUMINANCE_SCALE, 1e-5f);

    // Non-photometric (LEGACY_RELATIVE) directional light keeps intensity unscaled.
    PreparedViewData   legacyView;
    PreparedPointLight legacy;
    legacy.light.kind      = RenderLightKind::DIRECTIONAL;
    legacy.light.unit      = RenderLightUnit::LEGACY_RELATIVE;
    legacy.light.intensity = 3.25f;
    legacy.light.color     = {0.5f, 0.6f, 0.7f};
    legacy.light.direction = {-2.f, 0.f, 0.f};
    legacyView.lights.push_back(legacy);

    const ScenePrimaryDirectionalLight legacyResolved = ResolvePrimaryDirectionalLight(legacyView);
    EXPECT_TRUE(legacyResolved.valid);
    EXPECT_NEAR(legacyResolved.directionToLight.x, 1.f, 1e-5f);
    EXPECT_NEAR(legacyResolved.directionToLight.y, 0.f, 1e-5f);
    EXPECT_NEAR(legacyResolved.directionToLight.z, 0.f, 1e-5f);
    EXPECT_FLOAT_EQ(legacyResolved.intensity, 3.25f);
}

TEST(DecoupleStageContextBlindTest, ResolvePrimaryDirectionalLightMediumFallbackAndInvalidStates)
{
    PreparedViewData emptyView;

    // Neither view lights nor medium -> invalid.
    {
        const auto res = ResolvePrimaryDirectionalLight(emptyView, nullptr);
        EXPECT_FALSE(res.valid);
        EXPECT_FLOAT_EQ(res.intensity, 0.f);
    }

    // Medium with valid sunDirection and positive sunRadiance normalizes color by peak.
    {
        SceneHeightFog fog;
        fog.volume.sunDirection = {0.f, 6.f, 8.f};
        fog.volume.sunRadiance  = {2.f, 4.f, 8.f};
        const auto res          = ResolvePrimaryDirectionalLight(emptyView, &fog);
        EXPECT_TRUE(res.valid);
        EXPECT_NEAR(res.directionToLight.x, 0.f, 1e-5f);
        EXPECT_NEAR(res.directionToLight.y, 0.6f, 1e-5f);
        EXPECT_NEAR(res.directionToLight.z, 0.8f, 1e-5f);
        EXPECT_NEAR(res.color.x, 0.25f, 1e-5f);
        EXPECT_NEAR(res.color.y, 0.5f, 1e-5f);
        EXPECT_NEAR(res.color.z, 1.f, 1e-5f);
        EXPECT_NEAR(res.intensity, 8.f, 1e-5f);
    }

    // Medium with valid sunDirection and zero sunRadiance -> valid = true, intensity = 0, white color.
    {
        SceneHeightFog fog;
        fog.volume.sunDirection = {0.f, 1.f, 0.f};
        fog.volume.sunRadiance  = {0.f, 0.f, 0.f};
        const auto res          = ResolvePrimaryDirectionalLight(emptyView, &fog);
        EXPECT_TRUE(res.valid);
        EXPECT_FLOAT_EQ(res.intensity, 0.f);
        EXPECT_FLOAT_EQ(res.color.x, 1.f);
        EXPECT_FLOAT_EQ(res.color.y, 1.f);
        EXPECT_FLOAT_EQ(res.color.z, 1.f);
    }

    // Medium with NaN sunRadiance stays safe and finite.
    {
        const float    nan = std::numeric_limits<float>::quiet_NaN();
        SceneHeightFog fog;
        fog.volume.sunDirection = {0.f, 1.f, 0.f};
        fog.volume.sunRadiance  = {nan, nan, nan};
        const auto res          = ResolvePrimaryDirectionalLight(emptyView, &fog);
        EXPECT_TRUE(res.valid);
        EXPECT_FLOAT_EQ(res.intensity, 0.f);
        EXPECT_FLOAT_EQ(res.color.x, 1.f);
        EXPECT_FLOAT_EQ(res.color.y, 1.f);
        EXPECT_FLOAT_EQ(res.color.z, 1.f);
    }

    // Medium with zero or NaN sunDirection -> valid = false.
    {
        SceneHeightFog fog;
        fog.volume.sunDirection = {0.f, 0.f, 0.f};
        fog.volume.sunRadiance  = {5.f, 5.f, 5.f};
        EXPECT_FALSE(ResolvePrimaryDirectionalLight(emptyView, &fog).valid);

        fog.volume.sunDirection = {std::numeric_limits<float>::quiet_NaN(), 1.f, 0.f};
        EXPECT_FALSE(ResolvePrimaryDirectionalLight(emptyView, &fog).valid);
    }
}

TEST(DecoupleStageContextBlindTest, SlotTableViewContextAndAsSceneMediumProvider)
{
    struct SlotA {
        int value = 0;
    };
    struct SlotB {
        float weight = 0.f;
    };
    constexpr SceneExtensionTypeId kTypeA = MakeSceneExtensionTypeId("blind::SlotA");
    constexpr SceneExtensionTypeId kTypeB = MakeSceneExtensionTypeId("blind::SlotB");

    PreparedViewData      view;
    SceneStageViewContext nullSlotCtx{view};
    nullSlotCtx.SetSlot(kTypeA, std::make_shared<SlotA>(SlotA{42}));
    EXPECT_EQ(nullSlotCtx.GetSlot<SlotA>(kTypeA), nullptr);

    SceneStageSlotTable table;
    SceneStageViewContext ctx{view};
    ctx.slots = &table;

    // Zero typeId is ignored.
    ctx.SetSlot(0u, std::make_shared<SlotA>(SlotA{1}));
    EXPECT_EQ(ctx.GetSlot<SlotA>(0u), nullptr);

    // Independent types coexist and overwrite cleanly.
    ctx.SetSlot(kTypeA, std::make_shared<SlotA>(SlotA{11}));
    ctx.SetSlot(kTypeB, std::make_shared<SlotB>(SlotB{2.5f}));
    ASSERT_NE(ctx.GetSlot<SlotA>(kTypeA), nullptr);
    ASSERT_NE(ctx.GetSlot<SlotB>(kTypeB), nullptr);
    EXPECT_EQ(ctx.GetSlot<SlotA>(kTypeA)->value, 11);
    EXPECT_FLOAT_EQ(ctx.GetSlot<SlotB>(kTypeB)->weight, 2.5f);

    ctx.SetSlot(kTypeA, std::make_shared<SlotA>(SlotA{77}));
    ASSERT_NE(ctx.GetSlot<SlotA>(kTypeA), nullptr);
    EXPECT_EQ(ctx.GetSlot<SlotA>(kTypeA)->value, 77);
    EXPECT_FLOAT_EQ(ctx.GetSlot<SlotB>(kTypeB)->weight, 2.5f);

    table.Clear();
    EXPECT_EQ(ctx.GetSlot<SlotA>(kTypeA), nullptr);
    EXPECT_EQ(ctx.GetSlot<SlotB>(kTypeB), nullptr);

    // AsSceneMediumProvider resolves via IRenderStageContributor::QueryExtensionInterface without RTTI.
    IdleLifecycleContributor  plainContributor(Name("plain"));
    MediumProviderContributor mediumContributor;
    EXPECT_EQ(AsSceneMediumProvider(plainContributor), nullptr);
    const ISceneMediumProvider *provider = AsSceneMediumProvider(mediumContributor);
    ASSERT_NE(provider, nullptr);
    EXPECT_EQ(provider, static_cast<const ISceneMediumProvider *>(&mediumContributor));
    EXPECT_EQ(mediumContributor.QueryExtensionInterface(kTypeA), nullptr);

    // Verify promoted SceneMediumLayout constant is accessible from L0 header.
    EXPECT_GT(SCENE_MEDIUM_VECTOR_COUNT, 0u);
}

// ---------------------------------------------------------------------------
// 4. ViewportWorldBindingTracker
// ---------------------------------------------------------------------------

TEST(DecoupleViewportWorldBindingTrackerBlindTest, BindUnbindPruneAndExplicitUnbinds)
{
    ViewportWorldBindingTracker tracker;
    const ViewportId            vp1{1u, 1u};
    const ViewportId            vp2{2u, 1u};
    const ViewportId            vp3{3u, 1u};
    const Uuid                  w1 = Uuid::CreateWithSeed(101u);
    const Uuid                  w2 = Uuid::CreateWithSeed(202u);

    tracker.BindViewport(vp1, w1);
    tracker.BindViewport(vp2, w1);
    tracker.BindViewport(vp3, w2);
    EXPECT_EQ(tracker.FindWorld(vp1), std::optional<Uuid>{w1});
    EXPECT_EQ(tracker.FindWorld(vp2), std::optional<Uuid>{w1});
    EXPECT_EQ(tracker.FindWorld(vp3), std::optional<Uuid>{w2});
    EXPECT_FALSE(tracker.IsRetired(vp1));

    // Before any prepared views are observed, 0-view SyncPreparedViews does NOT prune active bindings.
    tracker.SyncPreparedViews({}, {}, [](const Uuid &) { return true; });
    EXPECT_EQ(tracker.FindWorld(vp1), std::optional<Uuid>{w1});
    EXPECT_EQ(tracker.FindWorld(vp2), std::optional<Uuid>{w1});
    EXPECT_EQ(tracker.FindWorld(vp3), std::optional<Uuid>{w2});

    // Once views are observed (only vp2 active), stale vp1 and vp3 are pruned.
    const std::array<PreparedViewData, 1> views = {{MakePreparedView({1u, 1u}, {10u, 1u}, vp2)}};
    tracker.SyncPreparedViews(views, {}, [](const Uuid &) { return true; });
    EXPECT_EQ(tracker.FindWorld(vp1), std::nullopt);
    EXPECT_EQ(tracker.FindWorld(vp2), std::optional<Uuid>{w1});
    EXPECT_EQ(tracker.FindWorld(vp3), std::nullopt);

    // UnbindViewport removes single viewport; UnbindWorld removes all matching viewports.
    tracker.BindViewport(vp1, w1);
    tracker.BindViewport(vp3, w2);
    tracker.UnbindViewport(vp1);
    EXPECT_EQ(tracker.FindWorld(vp1), std::nullopt);
    EXPECT_EQ(tracker.FindWorld(vp2), std::optional<Uuid>{w1});
    tracker.UnbindWorld(w1);
    EXPECT_EQ(tracker.FindWorld(vp2), std::nullopt);
    EXPECT_EQ(tracker.FindWorld(vp3), std::optional<Uuid>{w2});
}

TEST(DecoupleViewportWorldBindingTrackerBlindTest, SharedViewportDestructionRetirementAndZeroViewRecovery)
{
    ViewportWorldBindingTracker tracker;
    const ViewportId            vpShared{1u, 1u};
    const ViewportId            vpSolo{2u, 1u};
    const ViewportId            vpExplicit{3u, 1u};
    const ViewId                v1{10u, 1u};
    const ViewId                v2{11u, 1u};
    const ViewId                v3{12u, 1u};
    const ViewId                v4{13u, 1u};
    const SceneId               s1{100u, 1u};
    const SceneId               s2{200u, 1u};
    const Uuid                  w1 = Uuid::CreateWithSeed(301u);
    const Uuid                  w2 = Uuid::CreateWithSeed(302u);
    const Uuid                  w3 = Uuid::CreateWithSeed(303u);

    tracker.BindViewport(vpShared, w1);
    tracker.BindViewport(vpSolo, w2);
    tracker.BindViewport(vpExplicit, w3);

    const std::array<PreparedViewData, 4> views = {{
        MakePreparedView(v1, s1, vpShared),
        MakePreparedView(v2, s2, vpShared),
        MakePreparedView(v3, s1, vpSolo),
        MakePreparedView(v4, s1, vpExplicit),
    }};
    tracker.SyncPreparedViews(views, {}, [](const Uuid &) { return true; });

    // Destroying one of two views on vpShared must keep vpShared active.
    tracker.OnViewDestroyed(v1);
    EXPECT_EQ(tracker.FindWorld(vpShared), std::optional<Uuid>{w1});
    EXPECT_FALSE(tracker.IsRetired(vpShared));

    // Destroying scene s1 removes v3 (sole view on vpSolo) and v4 (sole view on vpExplicit),
    // retiring both, while v2 (in s2) keeps vpShared active.
    tracker.OnSceneDestroyed(s1);
    EXPECT_EQ(tracker.FindWorld(vpShared), std::optional<Uuid>{w1});
    EXPECT_FALSE(tracker.IsRetired(vpShared));
    EXPECT_EQ(tracker.FindWorld(vpSolo), std::nullopt);
    EXPECT_TRUE(tracker.IsRetired(vpSolo));
    EXPECT_EQ(tracker.FindWorld(vpExplicit), std::nullopt);
    EXPECT_TRUE(tracker.IsRetired(vpExplicit));

    // Destroying last view v2 on vpShared moves vpShared to retired.
    tracker.OnViewDestroyed(v2);
    EXPECT_EQ(tracker.FindWorld(vpShared), std::nullopt);
    EXPECT_TRUE(tracker.IsRetired(vpShared));

    // Explicit unbind clears retired vpExplicit; transitional 0-view frame preserves remaining retired entries.
    const std::array<ViewportId, 1> unbinds = {{vpExplicit}};
    tracker.SyncPreparedViews({}, unbinds, [](const Uuid &) { return true; });
    EXPECT_FALSE(tracker.IsRetired(vpExplicit));
    EXPECT_TRUE(tracker.IsRetired(vpShared));
    EXPECT_TRUE(tracker.IsRetired(vpSolo));

    // When views return: vpShared (resident w1) recovers, vpSolo (non-resident w2) is dropped.
    const std::array<PreparedViewData, 2> returningViews = {{
        MakePreparedView({20u, 1u}, s2, vpShared),
        MakePreparedView({21u, 1u}, s2, vpSolo),
    }};
    tracker.SyncPreparedViews(returningViews, {}, [&](const Uuid &wid) { return wid == w1; });
    EXPECT_EQ(tracker.FindWorld(vpShared), std::optional<Uuid>{w1});
    EXPECT_FALSE(tracker.IsRetired(vpShared));
    EXPECT_EQ(tracker.FindWorld(vpSolo), std::nullopt);
    EXPECT_FALSE(tracker.IsRetired(vpSolo));

    // Reset clears all maps and observed-views flag.
    tracker.Reset();
    EXPECT_EQ(tracker.FindWorld(vpShared), std::nullopt);
    tracker.BindViewport(vpSolo, w2);
    tracker.SyncPreparedViews({}, {}, [](const Uuid &) { return false; });
    EXPECT_EQ(tracker.FindWorld(vpSolo), std::optional<Uuid>{w2});
}

// ---------------------------------------------------------------------------
// 5. FrameOrchestrator direct lifecycle dispatch to idle IRenderStageContributor
// ---------------------------------------------------------------------------

TEST(DecoupleOrchestratorLifecycleBlindTest, IdleContributorReceivesCommitViewDestroySceneDestroyAndRetireDirectly)
{
    MockRenderBackendConfig cfg;
    cfg.autoCompleteOnSubmit = true;
    MockRenderBackend backend(cfg);

    FrameOrchestratorInit init;
    init.inflightFrames    = 2u;
    init.maxPendingPackets = 4u;
    init.frameWorkers      = 1u;

    auto created = FrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

    auto sceneFeature = std::make_shared<MinimalClearSceneFeature>();
    auto contributor  = std::make_shared<IdleLifecycleContributor>(Name("blind.idle"));

    constexpr RenderFeatureId kSceneFeatureId{0u, 1u};
    constexpr RenderFeatureId kContributorId{16u, 1u};
    constexpr SceneId         kSceneId{0u, 1u};
    constexpr ViewportId      kViewportId{0u, 1u};
    constexpr ViewId          kViewId{0u, 1u};

    // Frame 1: register scene feature + idle contributor (no extension payload ever sent).
    {
        auto packet      = std::make_unique<FramePacket>();
        packet->sequence = 1u;
        packet->featureCommands.push_back(RegisterRenderFeature{kSceneFeatureId, Name("scene"), sceneFeature});
        packet->featureCommands.push_back(RegisterSceneExtension{kContributorId, kSceneFeatureId, contributor});
        packet->commands.emplace_back(CreateScene{kSceneId, {}});
        packet->commands.emplace_back(CreateViewport{kViewportId, {ViewportKind::OFFSCREEN, {8u, 8u}, PixelFormat::RGBA8_UNORM, 0u}});
        ViewDesc viewDesc;
        viewDesc.scene  = kSceneId;
        viewDesc.output = kViewportId;
        packet->commands.emplace_back(CreateView{kViewId, viewDesc});
        ASSERT_EQ(orch.TrySubmit(packet).status, PacketSubmitStatus::ACCEPTED);
    }

    std::vector<RendererEvent> events;
    ASSERT_TRUE(WaitUntil([&] {
        auto batch = DrainEvents(orch);
        for (auto &ev : batch) {
            events.push_back(std::move(ev));
        }
        return std::any_of(events.begin(), events.end(), [](const RendererEvent &ev) {
            const auto *done = std::get_if<FrameCompleted>(&ev);
            return done != nullptr && done->sequence == 1u;
        });
    }));

    EXPECT_EQ(contributor->buildStageCalls.load(), 0u);
    EXPECT_TRUE(contributor->HasCommitted(1u));
    EXPECT_FALSE(contributor->HasDiscarded(1u));

    // Frame 2: destroy view -> idle contributor MUST receive OnViewDestroyed directly.
    {
        auto packet      = std::make_unique<FramePacket>();
        packet->sequence = 2u;
        packet->commands.emplace_back(DestroyView{kViewId});
        ASSERT_EQ(orch.TrySubmit(packet).status, PacketSubmitStatus::ACCEPTED);
    }
    ASSERT_TRUE(WaitUntil([&] {
        auto batch = DrainEvents(orch);
        for (auto &ev : batch) {
            events.push_back(std::move(ev));
        }
        return std::any_of(events.begin(), events.end(), [&](const RendererEvent &ev) {
            const auto *vd = std::get_if<ViewDestroyed>(&ev);
            return vd != nullptr && vd->view == kViewId;
        });
    }));
    EXPECT_TRUE(contributor->HasDestroyedView(kViewId));

    // Frame 3: destroy scene -> idle contributor MUST receive OnSceneDestroyed directly.
    {
        auto packet      = std::make_unique<FramePacket>();
        packet->sequence = 3u;
        packet->commands.emplace_back(DestroyScene{kSceneId});
        ASSERT_EQ(orch.TrySubmit(packet).status, PacketSubmitStatus::ACCEPTED);
    }
    ASSERT_TRUE(WaitUntil([&] {
        auto batch = DrainEvents(orch);
        for (auto &ev : batch) {
            events.push_back(std::move(ev));
        }
        return std::any_of(events.begin(), events.end(), [&](const RendererEvent &ev) {
            const auto *sd = std::get_if<SceneDestroyed>(&ev);
            return sd != nullptr && sd->scene == kSceneId;
        });
    }));
    EXPECT_TRUE(contributor->HasDestroyedScene(kSceneId));

    // Frame 4: retire extension -> OnRetired runs cleanly.
    {
        auto packet      = std::make_unique<FramePacket>();
        packet->sequence = 4u;
        packet->featureCommands.push_back(RetireSceneExtension{kContributorId, kSceneFeatureId});
        ASSERT_EQ(orch.TrySubmit(packet).status, PacketSubmitStatus::ACCEPTED);
    }
    ASSERT_TRUE(WaitUntil([&] { return contributor->retiredCalls.load() == 1u; }));

    orch.RequestShutdown();
    orch.Join();
    EXPECT_EQ(orch.GetState(), OrchestratorState::STOPPED);
}

TEST(DecoupleOrchestratorLifecycleBlindTest, ContributorReceivesOnFrameDiscardedWhenEncodeFails)
{
    MockRenderBackendConfig cfg;
    cfg.autoCompleteOnSubmit = true;
    MockRenderBackend backend(cfg);

    FrameOrchestratorInit init;
    init.inflightFrames    = 2u;
    init.maxPendingPackets = 4u;
    init.frameWorkers      = 1u;

    auto created = FrameOrchestrator::Create(backend, init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<FrameOrchestrator>>(created));
    auto &orch = *std::get<std::unique_ptr<FrameOrchestrator>>(created);

    auto sceneFeature = std::make_shared<MinimalClearSceneFeature>();
    auto contributor  = std::make_shared<IdleLifecycleContributor>(Name("blind.discard"));

    constexpr RenderFeatureId kSceneFeatureId{0u, 1u};
    constexpr RenderFeatureId kContributorId{17u, 1u};
    constexpr SceneId         kSceneId{0u, 1u};
    constexpr ViewportId      kViewportId{0u, 1u};
    constexpr ViewId          kViewId{0u, 1u};

    // Frame 1 succeeds and commits.
    {
        auto packet      = std::make_unique<FramePacket>();
        packet->sequence = 1u;
        packet->featureCommands.push_back(RegisterRenderFeature{kSceneFeatureId, Name("scene"), sceneFeature});
        packet->featureCommands.push_back(RegisterSceneExtension{kContributorId, kSceneFeatureId, contributor});
        packet->commands.emplace_back(CreateScene{kSceneId, {}});
        packet->commands.emplace_back(CreateViewport{kViewportId, {ViewportKind::OFFSCREEN, {8u, 8u}, PixelFormat::RGBA8_UNORM, 0u}});
        ViewDesc viewDesc;
        viewDesc.scene  = kSceneId;
        viewDesc.output = kViewportId;
        packet->commands.emplace_back(CreateView{kViewId, viewDesc});
        ASSERT_EQ(orch.TrySubmit(packet).status, PacketSubmitStatus::ACCEPTED);
    }
    ASSERT_TRUE(WaitUntil([&] {
        (void)DrainEvents(orch);
        return contributor->HasCommitted(1u);
    }));

    // Inject encode failure on Frame 2 -> must notify OnFrameDiscarded(2) and NOT OnFrameCommitted(2).
    backend.InjectNextEncodeFailure(FrameError{FrameErrorCode::ENCODE_FAILED, "Injected blind encode failure"});
    {
        auto packet      = std::make_unique<FramePacket>();
        packet->sequence = 2u;
        ASSERT_EQ(orch.TrySubmit(packet).status, PacketSubmitStatus::ACCEPTED);
    }

    ASSERT_TRUE(WaitUntil([&] {
        (void)DrainEvents(orch);
        return contributor->HasDiscarded(2u);
    }));
    EXPECT_FALSE(contributor->HasCommitted(2u));

    orch.RequestShutdown();
    orch.Join();
}
