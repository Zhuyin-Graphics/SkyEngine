#include <aurora/adaptor/renderer/ISceneRenderExtensionSource.h>
#include <aurora/backend/BackendTypes.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/ISceneExtensionSnapshot.h>
#include <aurora/renderer/RenderContributorRegistry.h>
#include <aurora/rhi/ShaderArtifact.h>
#include <aurora/shader/IShaderCompiler.h>
#include <aurora/shader/ShaderCacheService.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <common/MockRenderBackend.h>
#include <core/math/Matrix4.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>
#include <vegetation/VegetationRenderAdaptor.h>
#include <vegetation/adaptor/VegetationRenderFeature.h>
#include <vegetation/adaptor/VegetationRenderSource.h>

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace sky::vegetation::blind_test {
    namespace {

        constexpr float kPi = 3.14159265358979323846f;

        Matrix4 MakeForwardPerspectiveZeroToOne(float fovyRadians, float aspect, float nearZ, float farZ)
        {
            const float invHalfTan = std::cos(0.5f * fovyRadians) / std::sin(0.5f * fovyRadians);
            Matrix4     ret;
            ret[0][0] = invHalfTan / aspect;
            ret[1][1] = invHalfTan;
            ret[2][2] = -farZ / (farZ - nearZ);
            ret[2][3] = -1.f;
            ret[3][2] = -(farZ * nearZ) / (farZ - nearZ);
            return ret;
        }

        class ScopedShaderCompiler final {
        public:
            explicit ScopedShaderCompiler(aurora::IShaderCompiler *compilerPtr)
                : compiler(compilerPtr), previous(aurora::ShaderCompilerFactory::Get().GetCompiler()),
                  prevMemCache(aurora::ShaderCacheService::Get().IsMemoryOnlyCacheEnabled())
            {
                aurora::ShaderCacheService::Get().ResetForTesting();
                aurora::ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(true);
                aurora::ShaderCompilerFactory::Get().Register(compiler);
            }

            ~ScopedShaderCompiler()
            {
                aurora::ShaderCompilerFactory::Get().Unregister(compiler);
                if (previous != nullptr) {
                    aurora::ShaderCompilerFactory::Get().Register(previous);
                }
                aurora::ShaderCacheService::Get().ResetForTesting();
                aurora::ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(prevMemCache);
            }

            ScopedShaderCompiler(const ScopedShaderCompiler &)            = delete;
            ScopedShaderCompiler &operator=(const ScopedShaderCompiler &) = delete;

        private:
            aurora::IShaderCompiler *compiler     = nullptr;
            aurora::IShaderCompiler *previous     = nullptr;
            bool                     prevMemCache = false;
        };

        std::shared_ptr<aurora::ShaderFileSystem> MakeVegetationShaderFileSystem()
        {
            auto fs = std::make_shared<aurora::ShaderFileSystem>();
            fs->AddSearchPath(AURORA_SHADER_ASSET_DIR);
            fs->AddSearchPath(VEGETATION_SHADER_ASSET_DIR);
            return fs;
        }

        // Audits compute shader creation/destruction and injects partial GPU-Cull shader failures.
        class AuditingBackend final : public aurora::IRenderBackend {
        public:
            explicit AuditingBackend(aurora::MockRenderBackendConfig cfg = {}) : inner(std::move(cfg)) {}

            aurora::MockRenderBackend       &Mock() noexcept { return inner; }
            const aurora::MockRenderBackend &Mock() const noexcept { return inner; }

            void FailNthComputeShaderCreate(uint32_t ordinal)
            {
                std::lock_guard lock(mutex);
                failComputeShaderOrdinal = ordinal;
                computeShaderAttempts    = 0u;
            }

            void ClearShaderFailure()
            {
                std::lock_guard lock(mutex);
                failComputeShaderOrdinal = 0u;
            }

            uint32_t ComputeShaderAttempts() const noexcept
            {
                std::lock_guard lock(mutex);
                return computeShaderAttempts;
            }

            bool WasShaderDestroyed(aurora::ShaderHandle h) const
            {
                std::lock_guard lock(mutex);
                return destroyedShaders.contains(h);
            }

            aurora::ShaderHandle FirstCreatedComputeShader() const
            {
                std::lock_guard lock(mutex);
                return firstComputeShader;
            }

            aurora::API                        GetAPI() const noexcept override { return inner.GetAPI(); }
            const aurora::AdapterInfo         &GetAdapterInfo() const noexcept override { return inner.GetAdapterInfo(); }
            const aurora::BackendCapabilities &GetCapabilities() const noexcept override { return inner.GetCapabilities(); }
            aurora::PixelFormatFeatureFlags    GetFormatFeatureFlags(aurora::PixelFormat format) const noexcept override
            {
                return inner.GetFormatFeatureFlags(format);
            }

            std::variant<aurora::FrameError, aurora::BufferHandle> CreateBuffer(const aurora::BackendBufferDesc &desc) noexcept override
            {
                return inner.CreateBuffer(desc);
            }
            aurora::FrameOperationResult DestroyBuffer(aurora::BufferHandle handle) noexcept override { return inner.DestroyBuffer(handle); }
            aurora::FrameOperationResult
            WriteHostBuffer(aurora::BufferHandle handle, uint64_t offset, std::span<const std::byte> data) noexcept override
            {
                return inner.WriteHostBuffer(handle, offset, data);
            }

            std::variant<aurora::FrameError, aurora::ImageHandle>   CreateImage(const aurora::BackendImageDesc &desc) noexcept override
            {
                return inner.CreateImage(desc);
            }
            aurora::FrameOperationResult                            DestroyImage(aurora::ImageHandle handle) noexcept override
            {
                return inner.DestroyImage(handle);
            }
            std::variant<aurora::FrameError, aurora::SamplerHandle> CreateSampler(const aurora::BackendSamplerDesc &desc) noexcept override
            {
                return inner.CreateSampler(desc);
            }
            aurora::FrameOperationResult                            DestroySampler(aurora::SamplerHandle handle) noexcept override
            {
                return inner.DestroySampler(handle);
            }

            std::variant<aurora::FrameError, aurora::ShaderHandle> CreateShader(const aurora::BackendShaderDesc &desc) noexcept override
            {
                bool isCompute = false;
                for (const auto &stage : desc.stages) {
                    if (stage && stage->identity.stage == aurora::ShaderStageFlagBit::CS) {
                        isCompute = true;
                        break;
                    }
                }
                if (isCompute) {
                    std::lock_guard lock(mutex);
                    ++computeShaderAttempts;
                    if (failComputeShaderOrdinal != 0u && computeShaderAttempts == failComputeShaderOrdinal) {
                        return aurora::FrameError{aurora::FrameErrorCode::COMPILE_FAILED, "Injected partial GPU-Cull shader creation failure"};
                    }
                }
                const auto res = inner.CreateShader(desc);
                if (isCompute && std::holds_alternative<aurora::ShaderHandle>(res)) {
                    std::lock_guard lock(mutex);
                    if (!firstComputeShader.IsValid()) {
                        firstComputeShader = std::get<aurora::ShaderHandle>(res);
                    }
                }
                return res;
            }

            aurora::FrameOperationResult DestroyShader(aurora::ShaderHandle handle) noexcept override
            {
                const auto res = inner.DestroyShader(handle);
                if (std::holds_alternative<aurora::FrameOperationComplete>(res)) {
                    std::lock_guard lock(mutex);
                    destroyedShaders.insert(handle);
                }
                return res;
            }

            std::optional<aurora::BackendBufferDesc>            GetBufferDesc(aurora::BufferHandle handle) const noexcept override
            {
                return inner.GetBufferDesc(handle);
            }
            std::optional<aurora::BackendImageDesc>             GetImageDesc(aurora::ImageHandle handle) const noexcept override
            {
                return inner.GetImageDesc(handle);
            }
            std::optional<aurora::BackendSamplerDesc>           GetSamplerDesc(aurora::SamplerHandle handle) const noexcept override
            {
                return inner.GetSamplerDesc(handle);
            }
            std::shared_ptr<const aurora::ShaderReflection>     GetShaderReflection(aurora::ShaderHandle handle) const noexcept override
            {
                return inner.GetShaderReflection(handle);
            }
            std::shared_ptr<const aurora::ShaderParameterTable> GetShaderParameterTable(aurora::ShaderHandle handle) const noexcept override
            {
                return inner.GetShaderParameterTable(handle);
            }

            std::variant<aurora::FrameError, aurora::SurfaceHandle> CreateSurface(const aurora::BackendSurfaceDesc &desc) noexcept override
            {
                return inner.CreateSurface(desc);
            }
            aurora::SurfaceQueryResult   QuerySurface(aurora::SurfaceHandle handle) const noexcept override { return inner.QuerySurface(handle); }
            aurora::SurfaceAcquireResult AcquireSurface(aurora::SurfaceHandle handle, uint64_t timeoutNs) noexcept override
            {
                return inner.AcquireSurface(handle, timeoutNs);
            }
            aurora::FrameOperationResult AbandonSurface(aurora::SurfaceHandle handle, uint64_t acquireSerial) noexcept override
            {
                return inner.AbandonSurface(handle, acquireSerial);
            }
            aurora::FrameOperationResult ResizeSurface(aurora::SurfaceHandle handle, uint32_t width, uint32_t height) noexcept override
            {
                return inner.ResizeSurface(handle, width, height);
            }
            aurora::FrameOperationResult DestroySurface(aurora::SurfaceHandle handle) noexcept override { return inner.DestroySurface(handle); }

            std::variant<aurora::FrameError, aurora::BindlessHandle>
            RegisterBindlessImage(aurora::ImageHandle image, aurora::BindlessResourceKind kind) noexcept override
            {
                return inner.RegisterBindlessImage(image, kind);
            }
            std::variant<aurora::FrameError, aurora::BindlessHandle>
            RegisterBindlessBuffer(aurora::BufferHandle buffer, aurora::BindlessResourceKind kind, uint64_t offset, uint64_t range) noexcept override
            {
                return inner.RegisterBindlessBuffer(buffer, kind, offset, range);
            }
            std::variant<aurora::FrameError, aurora::BindlessHandle> RegisterBindlessSampler(aurora::SamplerHandle sampler) noexcept override
            {
                return inner.RegisterBindlessSampler(sampler);
            }
            aurora::FrameOperationResult UnregisterBindless(aurora::BindlessHandle handle) noexcept override
            {
                return inner.UnregisterBindless(handle);
            }

            std::variant<aurora::FrameError, std::unique_ptr<aurora::IFrameContext>>
            CreateFrameContext(const aurora::FrameContextInit &init) noexcept override
            {
                return inner.CreateFrameContext(init);
            }

            std::variant<aurora::FrameError, aurora::UploadStaging> AcquireUploadStaging(uint64_t size, uint64_t alignment) noexcept override
            {
                return inner.AcquireUploadStaging(size, alignment);
            }
            aurora::FrameOperationResult ReleaseUploadStaging(uint64_t stagingToken) noexcept override
            {
                return inner.ReleaseUploadStaging(stagingToken);
            }
            std::variant<aurora::FrameError, aurora::SyncPoint>
            SubmitUploads(std::span<const aurora::UploadCommand> commands, aurora::QueueClass preferredQueue) noexcept override
            {
                return inner.SubmitUploads(commands, preferredQueue);
            }
            aurora::UploadStatus QueryUpload(aurora::SyncPoint point) const noexcept override { return inner.QueryUpload(point); }
            aurora::TimelineId   GetUploadTimelineId() const noexcept override { return inner.GetUploadTimelineId(); }
            uint64_t             AddUploadCompletionListener(std::function<void()> callback) override
            {
                return inner.AddUploadCompletionListener(std::move(callback));
            }
            void RemoveUploadCompletionListener(uint64_t listenerId) noexcept override
            {
                inner.RemoveUploadCompletionListener(listenerId);
            }

            aurora::RetireSet CaptureRetireSet() const noexcept override { return inner.CaptureRetireSet(); }
            bool              IsRetired(const aurora::RetireSet &retireSet) const noexcept override { return inner.IsRetired(retireSet); }
            bool              IsPointCompleted(aurora::SyncPoint point) const noexcept override { return inner.IsPointCompleted(point); }
            void              EnqueueRetire(aurora::RetireSet retireSet, std::function<void()> releaser) override
            {
                inner.EnqueueRetire(std::move(retireSet), std::move(releaser));
            }
            size_t                        ReclaimRetired() noexcept override { return inner.ReclaimRetired(); }
            bool                          SetTransientAliasingMode(aurora::TransientAliasingMode mode) noexcept override
            {
                return inner.SetTransientAliasingMode(mode);
            }
            aurora::TransientAliasingMode GetTransientAliasingMode() const noexcept override { return inner.GetTransientAliasingMode(); }
            void                          WaitIdle() noexcept override { inner.WaitIdle(); }

        private:
            aurora::MockRenderBackend      inner;
            mutable std::mutex             mutex;
            uint32_t                       failComputeShaderOrdinal = 0u;
            uint32_t                       computeShaderAttempts    = 0u;
            aurora::ShaderHandle           firstComputeShader;
            std::set<aurora::ShaderHandle> destroyedShaders;
        };

        class FailingComputeShaderCompiler final : public aurora::IShaderCompiler {
        public:
            explicit FailingComputeShaderCompiler(uint32_t failOnComputeOrdinal) : failOrdinal(failOnComputeOrdinal) {}

            void     ClearFailure() noexcept { failOrdinal.store(0u, std::memory_order_release); }
            uint32_t ComputeCompileCount() const noexcept { return computeCompiles.load(std::memory_order_acquire); }

            bool Compile(const aurora::ShaderCompileDesc &desc, aurora::ShaderCompileResult &result) override
            {
                if (desc.stage == aurora::ShaderStageFlagBit::CS) {
                    const uint32_t n      = computeCompiles.fetch_add(1u, std::memory_order_acq_rel) + 1u;
                    const uint32_t target = failOrdinal.load(std::memory_order_acquire);
                    if (target != 0u && n == target) {
                        result.errorInfo = "Injected Slang partial compute compile failure";
                        return false;
                    }
                }
                return slang.Compile(desc, result);
            }

            bool InspectVariants(const aurora::ShaderCompileDesc &desc,
                                 std::vector<aurora::ShaderVariantBinding> &bindings,
                                 std::string &error) override
            {
                return slang.InspectVariants(desc, bindings, error);
            }

            aurora::ShaderProducerIdentity GetProducerIdentity() const override { return slang.GetProducerIdentity(); }
            aurora::ShaderProducerIdentity GetProducerIdentity(aurora::ShaderTarget target) const override
            {
                return slang.GetProducerIdentity(target);
            }

        private:
            aurora::ShaderCompilerSlang slang;
            std::atomic<uint32_t>       failOrdinal{0u};
            std::atomic<uint32_t>       computeCompiles{0u};
        };

        // Test-local handle ledger retiring remaining handles via public IRenderBackend::EnqueueRetire.
        struct LocalResourceLedger final {
            std::set<aurora::ShaderHandle> shaders;
            std::set<aurora::BufferHandle> buffers;

            void RetireAll(aurora::IRenderBackend &backend)
            {
                if (shaders.empty() && buffers.empty()) {
                    return;
                }
                std::vector<aurora::ShaderHandle> retiredShaders(shaders.begin(), shaders.end());
                std::vector<aurora::BufferHandle> retiredBuffers(buffers.begin(), buffers.end());
                shaders.clear();
                buffers.clear();
                backend.EnqueueRetire(backend.CaptureRetireSet(),
                                      [&backend, s = std::move(retiredShaders), b = std::move(retiredBuffers)]() {
                                          for (const auto handle : s) {
                                              (void)backend.DestroyShader(handle);
                                          }
                                          for (const auto handle : b) {
                                              (void)backend.DestroyBuffer(handle);
                                          }
                                      });
            }
        };

        // Public-only FrameFeaturePrepareContext routing shaders and persistent buffers straight to IRenderBackend.
        class DirectPrepareContext final : public aurora::FrameFeaturePrepareContext {
        public:
            DirectPrepareContext(aurora::IRenderBackend &inBackend, const aurora::FrameBuildInputs &inInputs, LocalResourceLedger &inLedger)
                : backend(inBackend), inputs(inInputs), ledger(inLedger)
            {
            }

            aurora::RendererInfo GetRendererInfo() const override
            {
                aurora::RendererInfo info;
                info.backend        = backend.GetAPI();
                info.inflightFrames = 2u;
                return info;
            }

            const aurora::FrameBuildInputs &GetInputs() const override { return inputs; }

            std::variant<aurora::FrameError, aurora::ShaderHandle> CreateShader(const aurora::RenderTechniqueData &data) override
            {
                aurora::BackendShaderDesc desc;
                if (data.vertex) {
                    desc.stages.push_back(data.vertex);
                }
                if (data.fragment) {
                    desc.stages.push_back(data.fragment);
                }
                if (data.compute) {
                    desc.stages.push_back(data.compute);
                }
                desc.reflection       = data.reflection;
                desc.bindingPolicies  = data.bindingPolicies;
                desc.parameterAliases = data.parameterAliases;
                if (!data.specialization.entries.empty()) {
                    desc.specialization = data.specialization;
                }
                auto res = backend.CreateShader(desc);
                if (const auto *handle = std::get_if<aurora::ShaderHandle>(&res)) {
                    ledger.shaders.insert(*handle);
                }
                return res;
            }

            aurora::FrameOperationResult DestroyShader(aurora::ShaderHandle handle) override
            {
                ledger.shaders.erase(handle);
                return backend.DestroyShader(handle);
            }

            std::shared_ptr<const aurora::ShaderReflection> GetShaderReflection(aurora::ShaderHandle handle) const noexcept override
            {
                return backend.GetShaderReflection(handle);
            }

            std::shared_ptr<const aurora::ShaderParameterTable> GetShaderParameterTable(aurora::ShaderHandle handle) const noexcept override
            {
                return backend.GetShaderParameterTable(handle);
            }

            std::variant<aurora::FrameError, aurora::BufferHandle> CreatePersistentBuffer(const aurora::Buffer::Descriptor &desc) override
            {
                aurora::BackendBufferDesc bd;
                bd.size   = desc.size;
                bd.usage  = desc.usage;
                bd.memory = desc.memory;
                auto res  = backend.CreateBuffer(bd);
                if (const auto *handle = std::get_if<aurora::BufferHandle>(&res)) {
                    ledger.buffers.insert(*handle);
                }
                return res;
            }

            aurora::FrameOperationResult DestroyPersistentBuffer(aurora::BufferHandle handle) override
            {
                ledger.buffers.erase(handle);
                return backend.DestroyBuffer(handle);
            }

        private:
            aurora::IRenderBackend         &backend;
            const aurora::FrameBuildInputs &inputs;
            LocalResourceLedger            &ledger;
        };

        class AuditingBuildContext final : public aurora::FrameGraphBuildContext {
        public:
            explicit AuditingBuildContext(const aurora::FrameBuildInputs &inInputs) : inputs(inInputs) {}

            std::variant<aurora::FrameError, aurora::GraphBufferHandle> CreateBuffer(const aurora::Buffer::Descriptor &) override
            {
                return aurora::GraphBufferHandle{nextBuf++};
            }
            std::variant<aurora::FrameError, aurora::GraphImageHandle> CreateImage(const aurora::Image::Descriptor &) override
            {
                return aurora::GraphImageHandle{nextImg++};
            }
            aurora::FrameOperationResult Copy(aurora::BufferCopyPass) override { return aurora::FrameOperationComplete{}; }
            aurora::FrameOperationResult Copy(aurora::BufferImageCopyPass) override { return aurora::FrameOperationComplete{}; }
            aurora::FrameOperationResult Raster(aurora::FrameRasterPass) override
            {
                ++rasterPasses;
                return aurora::FrameOperationComplete{};
            }
            aurora::FrameOperationResult Compute(aurora::FrameComputePass) override
            {
                ++computePasses;
                return aurora::FrameOperationComplete{};
            }
            aurora::FrameOperationResult ClearImage(aurora::ClearImagePass) override { return aurora::FrameOperationComplete{}; }
            aurora::FrameOperationResult Export(aurora::GraphBufferExport) override { return aurora::FrameOperationComplete{}; }
            aurora::FrameOperationResult Export(aurora::GraphImageHandle) override { return aurora::FrameOperationComplete{}; }

            const aurora::FrameBuildInputs          &GetInputs() const override { return inputs; }
            std::optional<aurora::FrameRenderTarget> GetOutput(aurora::ViewportId) const override { return std::nullopt; }
            std::optional<aurora::GraphImageHandle>  ResolveViewOutput(aurora::ViewOutputRef) const override { return std::nullopt; }
            std::optional<aurora::GraphImageHandle>  ResolveImage(const aurora::RenderResourceKey &) const override { return std::nullopt; }
            std::variant<aurora::FrameError, aurora::ShaderHandle> CreateShader(const aurora::RenderTechniqueData &) override
            {
                return aurora::FrameError{aurora::FrameErrorCode::UNSUPPORTED, "unused"};
            }
            std::variant<aurora::FrameError, aurora::SamplerHandle> CreateSampler(const aurora::Sampler::Descriptor &) override
            {
                return aurora::SamplerHandle{1u, 1u};
            }
            std::variant<aurora::FrameError, aurora::RasterBufferRange>
            Upload(std::span<const std::byte> data, aurora::BufferUsageFlags, uint64_t) override
            {
                return aurora::RasterBufferRange{aurora::GraphBufferHandle{1u, nextBuf++}, 0u, static_cast<uint64_t>(data.size())};
            }
            std::variant<aurora::FrameError, aurora::RasterUniformBinding>
            WriteUniform(uint32_t set, uint32_t binding, std::span<const std::byte> data, aurora::ShaderResourceType) override
            {
                return aurora::RasterUniformBinding{
                    set, binding, aurora::RasterBufferRange{aurora::GraphBufferHandle{1u, nextBuf++}, 0u, static_cast<uint64_t>(data.size())}, 0u};
            }
            std::variant<aurora::FrameError, aurora::FramePersistentBuffer>
            CreatePersistentBuffer(const aurora::Buffer::Descriptor &desc) override
            {
                const aurora::BufferHandle handle{nextBuf++, 1u};
                return MakePersistentBuffer(handle, desc);
            }
            std::variant<aurora::FrameError, aurora::FrameImportedBuffer>
            ImportPersistentBuffer(const aurora::FramePersistentBuffer &, aurora::CopyBufferState) override
            {
                return aurora::FrameImportedBuffer{aurora::GraphBufferHandle{1u, nextBuf++}, true};
            }

            const aurora::FrameBuildInputs &inputs;
            uint32_t                        nextBuf       = 1u;
            uint32_t                        nextImg       = 1u;
            uint32_t                        rasterPasses  = 0u;
            uint32_t                        computePasses = 0u;
        };

    } // namespace

    // -------------------------------------------------------------------------
    // 1. Vegetation world switch / view recreation (P1-15)
    // -------------------------------------------------------------------------

    TEST(VegetationWorldSwitch, PopulatedToEmptyWorldUnbindsCleanlyAndViewRecreationRecovers)
    {
        aurora::ShaderCompilerSlang slangCompiler;
        ScopedShaderCompiler        compilerGuard(&slangCompiler);
        const auto                  shaderFs = MakeVegetationShaderFileSystem();

        AuditingBackend         backend;
        aurora::ShaderResources shaderRes;
        shaderRes.mode    = aurora::ShaderResourceMode::DEVELOPMENT;
        shaderRes.sources = shaderFs;

        const aurora::RenderFeatureId sceneFeatId{aurora::BuiltinRenderFeatureIndex::RUNTIME_SCENE, 1u};
        const aurora::RenderFeatureId vegFeatId = aurora::RenderContributorRegistry::Get()->AcquireFeatureId("blind.vegetation.p1_15");
        VegetationRenderSource        vegSource(vegFeatId);

        const aurora::SceneId    scene{0u, 1u};
        const aurora::ViewId     view1{0u, 1u};
        const aurora::ViewId     view2{0u, 2u};
        const aurora::ViewportId vp{0u, 1u};
        const Uuid               worldA     = Uuid::Create();
        const Uuid               worldEmpty = Uuid::Create();

        VegetationWindConfig   wind;
        VegetationRenderConfig vegCfg;
        vegCfg.preferGpuDriven = false;
        vegSource.OnRenderConfigChanged(worldA, wind, vegCfg);

        VegetationRenderCell cell;
        cell.cellX  = 0;
        cell.cellY  = 0;
        cell.bounds = AABB{Vector3{-8.f, -3.f, -20.f}, Vector3{8.f, 2.f, -5.f}};
        for (uint32_t i = 0; i < 16u; ++i) {
            VegetationInstance inst;
            inst.position     = Vector3{static_cast<float>(i % 4u) * 2.f - 3.f, -1.f, -10.f - static_cast<float>(i / 4u) * 2.f};
            inst.scale        = 1.f;
            inst.speciesIndex = i % 4u;
            cell.instances.push_back(inst);
        }
        vegSource.OnCellLoaded(worldA, cell);

        std::vector<aurora::SceneExtensionSourceView> viewsStorage;
        auto makeSourceCtx = [&](const Uuid &worldId, bool includeView) {
            viewsStorage.clear();
            if (includeView) {
                viewsStorage.push_back(aurora::SceneExtensionSourceView{worldId, vp, Vector3{0.f, 0.f, 0.f}});
            }
            return aurora::SceneExtensionSourceContext{
                .scene     = sceneFeatId,
                .hostEpoch = 1u,
                .renderer  = aurora::RendererInfo{.backend = backend.GetAPI()},
                .resources = nullptr,
                .views     = viewsStorage,
                .shaders   = shaderRes,
            };
        };

        auto makePreparedView = [&](aurora::ViewId id) {
            aurora::PreparedViewData pvd;
            pvd.id                  = id;
            pvd.view.scene          = scene;
            pvd.view.output         = vp;
            pvd.view.view           = aurora::RenderIdentityMatrix();
            pvd.view.projection     = MakeForwardPerspectiveZeroToOne(kPi * 0.5f, 1.f, 0.1f, 200.f);
            pvd.view.cameraPosition = Vector3{0.f, 0.f, 0.f};
            return pvd;
        };

        LocalResourceLedger                      ledger;
        std::shared_ptr<aurora::PreparedFrame>   lastPrepared;
        auto runPrepare = [&](VegetationRenderFeature &feat, uint64_t seq, std::optional<aurora::ViewId> activeView, const aurora::FramePacket &pkt) {
            auto prepared            = std::make_shared<aurora::PreparedFrame>();
            prepared->packetSequence = seq;
            prepared->extensions     = pkt.extensions;
            if (activeView.has_value()) {
                prepared->views.push_back(makePreparedView(*activeView));
            }
            aurora::FrameBuildInputs inputs;
            inputs.prepared = prepared;
            DirectPrepareContext prepCtx(backend, inputs, ledger);
            ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feat.OnPrepare(prepCtx)));
            feat.OnFrameCommitted(seq);
            lastPrepared = std::move(prepared);
        };

        // Frame 1: bind viewport to worldA -> vegetation registers and WantsBuildWithoutPayload becomes true.
        aurora::FramePacket pkt1;
        pkt1.sequence = 1u;
        ASSERT_FALSE(vegSource.Append(pkt1, makeSourceCtx(worldA, true)).has_value());
        ASSERT_EQ(pkt1.extensions.size(), 1u);
        const auto feature = vegSource.GetFeature();
        ASSERT_NE(feature, nullptr);
        runPrepare(*feature, 1u, view1, pkt1);
        EXPECT_TRUE(feature->WantsBuildWithoutPayload(vp));
        EXPECT_EQ(feature->GetStats().residentCells, 1u);
        EXPECT_EQ(feature->GetStats().residentInstances, 16u);

        // Frame 2: steady state worldA emits 0 payload and keeps viewport bound.
        aurora::FramePacket pkt2;
        pkt2.sequence = 2u;
        ASSERT_FALSE(vegSource.Append(pkt2, makeSourceCtx(worldA, true)).has_value());
        EXPECT_TRUE(pkt2.extensions.empty());
        runPrepare(*feature, 2u, view1, pkt2);
        EXPECT_TRUE(feature->WantsBuildWithoutPayload(vp));

        // Frame 3: switch viewport to worldEmpty -> lightweight unbind emitted, zero ghost draws!
        aurora::FramePacket pkt3;
        pkt3.sequence = 3u;
        ASSERT_FALSE(vegSource.Append(pkt3, makeSourceCtx(worldEmpty, true)).has_value());
        ASSERT_EQ(pkt3.extensions.size(), 1u);
        EXPECT_FALSE(feature->Validate(pkt3.extensions[0]).has_value());
        const auto *unbindSnap = aurora::CastExtensionSnapshot<VegetationFrameSnapshot>(pkt3.extensions[0].snapshot);
        ASSERT_NE(unbindSnap, nullptr);
        EXPECT_TRUE(unbindSnap->unbindViewport);
        runPrepare(*feature, 3u, view1, pkt3);
        EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp));

        {
            const uint64_t           framesBeforeEmpty = feature->GetStats().cpuFallbackFrames + feature->GetStats().gpuDrivenFrames;
            aurora::FrameBuildInputs buildInputs;
            buildInputs.prepared = lastPrepared;
            AuditingBuildContext          buildCtx(buildInputs);
            aurora::SceneStageViewContext viewStage{lastPrepared->views.front()};
            viewStage.color  = aurora::GraphImageHandle{100u};
            viewStage.depth  = aurora::GraphImageHandle{101u};
            viewStage.extent = aurora::Extent2D{64u, 64u};
            aurora::FrameExtensionPayload emptyPayload;
            emptyPayload.feature = feature->GetName();
            emptyPayload.outputs = {vp};
            ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
                feature->OnBuildStage(aurora::RenderStage::PRE_VIEW_COMPUTE, buildCtx, viewStage, emptyPayload)));
            ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
                feature->OnBuildStage(aurora::RenderStage::OPAQUE, buildCtx, viewStage, emptyPayload)));
            EXPECT_EQ(buildCtx.computePasses, 0u);
            EXPECT_EQ(buildCtx.rasterPasses, 0u);
            EXPECT_EQ(feature->GetStats().cpuFallbackFrames + feature->GetStats().gpuDrivenFrames, framesBeforeEmpty);
        }

        // Frame 4: steady state worldEmpty emits 0 payload and remains unbound.
        aurora::FramePacket pkt4;
        pkt4.sequence = 4u;
        ASSERT_FALSE(vegSource.Append(pkt4, makeSourceCtx(worldEmpty, true)).has_value());
        EXPECT_TRUE(pkt4.extensions.empty());
        runPrepare(*feature, 4u, view1, pkt4);
        EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp));

        // Frame 5: switch back to worldA -> recovers binding.
        aurora::FramePacket pkt5;
        pkt5.sequence = 5u;
        ASSERT_FALSE(vegSource.Append(pkt5, makeSourceCtx(worldA, true)).has_value());
        ASSERT_FALSE(pkt5.extensions.empty());
        runPrepare(*feature, 5u, view1, pkt5);
        EXPECT_TRUE(feature->WantsBuildWithoutPayload(vp));

        // Frame 6a: view disappears from prepared->views with no payload -> OnPrepare prunes stale viewportWorlds.
        {
            aurora::FramePacket emptyPkt;
            emptyPkt.sequence = 6u;
            runPrepare(*feature, 6u, std::nullopt, emptyPkt);
            EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp));
        }

        // Frame 6b: source observes view1 destroyed and notifies feature.
        {
            aurora::FramePacket pkt6;
            pkt6.sequence = 7u;
            ASSERT_FALSE(vegSource.Append(pkt6, makeSourceCtx(worldA, false)).has_value());
            feature->OnViewDestroyed(view1);
            runPrepare(*feature, 7u, std::nullopt, pkt6);
            EXPECT_FALSE(feature->WantsBuildWithoutPayload(vp));
        }

        // Frame 7: recreate view2 on the same output vp bound to worldA -> recovers cleanly!
        {
            aurora::FramePacket pkt7;
            pkt7.sequence = 8u;
            ASSERT_FALSE(vegSource.Append(pkt7, makeSourceCtx(worldA, true)).has_value());
            ASSERT_FALSE(pkt7.extensions.empty());
            runPrepare(*feature, 8u, view2, pkt7);
            EXPECT_TRUE(feature->WantsBuildWithoutPayload(vp));
            EXPECT_EQ(feature->GetStats().residentCells, 1u);
            EXPECT_EQ(feature->GetStats().residentInstances, 16u);
        }

        feature->OnRetired();
        ledger.RetireAll(backend);
        backend.ReclaimRetired();
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().buffers, 0u);
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().shaders, 0u);
    }

    // -------------------------------------------------------------------------
    // 2. Vegetation GPU-Cull partial failure (P1-16)
    // -------------------------------------------------------------------------

    TEST(VegetationGpuCullFailure, PartialCreateShaderFailureDestroysFirstShaderAndLatchesUntilRetired)
    {
        aurora::ShaderCompilerSlang slangCompiler;
        ScopedShaderCompiler        compilerGuard(&slangCompiler);
        const auto                  shaderFs = MakeVegetationShaderFileSystem();

        AuditingBackend backend;
        // First GPU-Cull compute shader (cullReset) succeeds; second (cullPopulate) fails.
        backend.FailNthComputeShaderCreate(2u);

        aurora::ShaderResources shaderRes;
        shaderRes.mode    = aurora::ShaderResourceMode::DEVELOPMENT;
        shaderRes.sources = shaderFs;
        VegetationRenderFeature feature(shaderRes);

        const aurora::ViewportId vp{0u, 1u};
        const aurora::ViewId     viewId{0u, 1u};
        const aurora::SceneId    sceneId{0u, 1u};
        const Uuid               worldId = Uuid::Create();

        VegetationRenderSnapshot snap;
        snap.worldId                = worldId;
        snap.revision               = 1u;
        snap.resetAll               = true;
        snap.config.preferGpuDriven = true;
        VegetationRenderCell cell;
        cell.cellX  = 0;
        cell.cellY  = 0;
        cell.bounds = AABB{Vector3{-8.f, -2.f, -20.f}, Vector3{8.f, 2.f, -4.f}};
        for (uint32_t i = 0; i < 8u; ++i) {
            VegetationInstance inst;
            inst.position = Vector3{static_cast<float>(i) - 4.f, 0.f, -10.f};
            cell.instances.push_back(inst);
        }
        snap.addedOrUpdated.push_back(std::move(cell));

        auto payloadRes = EncodeVegetationRenderSnapshot(snap, vp);
        ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(payloadRes));
        const aurora::FrameExtensionPayload payload = std::get<aurora::FrameExtensionPayload>(std::move(payloadRes));

        LocalResourceLedger ledger;

        auto runPrepareFrame = [&](uint64_t seq, bool withPayload) {
            auto prepared            = std::make_shared<aurora::PreparedFrame>();
            prepared->packetSequence = seq;
            aurora::PreparedViewData pvd;
            pvd.id              = viewId;
            pvd.view.scene      = sceneId;
            pvd.view.output     = vp;
            pvd.view.projection = MakeForwardPerspectiveZeroToOne(kPi * 0.5f, 1.f, 0.1f, 200.f);
            prepared->views.push_back(std::move(pvd));
            if (withPayload) {
                prepared->extensions.push_back(payload);
            }
            aurora::FrameBuildInputs inputs;
            inputs.prepared = prepared;
            DirectPrepareContext prepCtx(backend, inputs, ledger);
            const auto           res = feature.OnPrepare(prepCtx);
            EXPECT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(res));
        };

        // Frame 1: 1st compute shader succeeds, 2nd fails -> 1st shader must be destroyed (zero leak).
        runPrepareFrame(1u, true);
        const aurora::ShaderHandle firstCs = backend.FirstCreatedComputeShader();
        ASSERT_TRUE(firstCs.IsValid());
        EXPECT_TRUE(backend.WasShaderDestroyed(firstCs));
        EXPECT_EQ(backend.ComputeShaderAttempts(), 2u);

        // Frames 2..5: unavailability latched -> zero retry attempts.
        for (uint64_t seq = 2u; seq <= 5u; ++seq) {
            runPrepareFrame(seq, false);
        }
        EXPECT_EQ(backend.ComputeShaderAttempts(), 2u);

        // Retiring the feature clears the unavailability latch and allows retry cleanly.
        feature.OnRetired();
        ledger.RetireAll(backend);
        backend.ReclaimRetired();
        backend.ClearShaderFailure();
        runPrepareFrame(6u, true);
        EXPECT_EQ(backend.ComputeShaderAttempts(), 4u);

        feature.OnRetired();
        ledger.RetireAll(backend);
        backend.ReclaimRetired();
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().shaders, 0u);
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().buffers, 0u);
    }

    TEST(VegetationGpuCullFailure, PartialSlangCompileFailureDestroysFirstShaderAndStopsRecompiles)
    {
        FailingComputeShaderCompiler failingCompiler(2u);
        ScopedShaderCompiler         compilerGuard(&failingCompiler);
        const auto                   shaderFs = MakeVegetationShaderFileSystem();

        AuditingBackend         backend;
        aurora::ShaderResources shaderRes;
        shaderRes.mode    = aurora::ShaderResourceMode::DEVELOPMENT;
        shaderRes.sources = shaderFs;
        VegetationRenderFeature feature(shaderRes);

        const aurora::ViewportId vp{0u, 1u};
        const aurora::ViewId     viewId{0u, 1u};
        const aurora::SceneId    sceneId{0u, 1u};
        const Uuid               worldId = Uuid::Create();

        VegetationRenderSnapshot snap;
        snap.worldId                = worldId;
        snap.revision               = 1u;
        snap.resetAll               = true;
        snap.config.preferGpuDriven = true;
        VegetationRenderCell cell;
        cell.cellX  = 0;
        cell.cellY  = 0;
        cell.bounds = AABB{Vector3{-8.f, -2.f, -20.f}, Vector3{8.f, 2.f, -4.f}};
        cell.instances.push_back(VegetationInstance{.position = Vector3{0.f, 0.f, -10.f}});
        snap.addedOrUpdated.push_back(std::move(cell));

        const auto payload = std::get<aurora::FrameExtensionPayload>(EncodeVegetationRenderSnapshot(snap, vp));

        LocalResourceLedger ledger;

        auto runPrepare = [&](uint64_t seq, bool withPayload) {
            auto prepared            = std::make_shared<aurora::PreparedFrame>();
            prepared->packetSequence = seq;
            aurora::PreparedViewData pvd;
            pvd.id              = viewId;
            pvd.view.scene      = sceneId;
            pvd.view.output     = vp;
            pvd.view.projection = MakeForwardPerspectiveZeroToOne(kPi * 0.5f, 1.f, 0.1f, 200.f);
            prepared->views.push_back(std::move(pvd));
            if (withPayload) {
                prepared->extensions.push_back(payload);
            }
            aurora::FrameBuildInputs inputs;
            inputs.prepared = prepared;
            DirectPrepareContext prepCtx(backend, inputs, ledger);
            EXPECT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnPrepare(prepCtx)));
        };

        // Frame 1: 1st CS compiles & creates handle; 2nd CS fails Slang compile -> 1st handle destroyed.
        runPrepare(1u, true);
        const aurora::ShaderHandle firstCs = backend.FirstCreatedComputeShader();
        ASSERT_TRUE(firstCs.IsValid());
        EXPECT_TRUE(backend.WasShaderDestroyed(firstCs));
        const uint32_t compilesAfterFrame1 = failingCompiler.ComputeCompileCount();
        EXPECT_EQ(compilesAfterFrame1, 2u);

        // Subsequent frames must perform zero Slang CS recompile attempts while latched.
        for (uint64_t seq = 2u; seq <= 6u; ++seq) {
            runPrepare(seq, false);
        }
        EXPECT_EQ(failingCompiler.ComputeCompileCount(), compilesAfterFrame1);

        // OnRetired clears the latch so retry compiles and succeeds.
        feature.OnRetired();
        ledger.RetireAll(backend);
        backend.ReclaimRetired();
        failingCompiler.ClearFailure();
        runPrepare(7u, true);
        EXPECT_GT(failingCompiler.ComputeCompileCount(), compilesAfterFrame1);

        feature.OnRetired();
        ledger.RetireAll(backend);
        backend.ReclaimRetired();
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().shaders, 0u);
        EXPECT_EQ(backend.Mock().GetLiveResourceCounts().buffers, 0u);
    }

} // namespace sky::vegetation::blind_test
