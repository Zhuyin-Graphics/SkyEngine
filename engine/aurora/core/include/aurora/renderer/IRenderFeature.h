#pragma once

#include <aurora/backend/BackendTypes.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/rdg/FrameBindings.h>
#include <aurora/renderer/ISceneExtensionSnapshot.h>
#include <aurora/renderer/PreparedFrameTypes.h>
#include <aurora/rhi/SwapChain.h>
#include <span>
#include <utility>

namespace sky::aurora {

    class IRenderBackend;
    class IFrameContext;

    struct FrameRenderTarget {
        FrameOutputInfo  output;
        GraphImageHandle color;
        uint64_t         revision  = 0;
        SurfaceTransform transform = SurfaceTransform::IDENTITY;
        // A prior producer requested export; Compile still validates content at every read and export.
        bool    exportRequested = false;
        Matrix4 logicalToClip   = RenderIdentityMatrix();
    };

    class FramePersistentImage {
    public:
        FramePersistentImage()                                        = default;
        FramePersistentImage(const FramePersistentImage &)            = default;
        FramePersistentImage &operator=(const FramePersistentImage &) = default;
        FramePersistentImage(FramePersistentImage &&other) noexcept
            : image(std::exchange(other.image, ImageHandle{}))
            , descriptor(other.descriptor)
            , owner(std::move(other.owner))
            , borrowerPin(std::move(other.borrowerPin))
            , ownerBackend(std::exchange(other.ownerBackend, nullptr))
            , ownerContext(std::exchange(other.ownerContext, nullptr))
            , ownerAnchor(std::exchange(other.ownerAnchor, std::weak_ptr<const void>{}))
        {
        }
        FramePersistentImage &operator=(FramePersistentImage &&other) noexcept
        {
            if (this != &other) {
                image        = std::exchange(other.image, ImageHandle{});
                descriptor   = other.descriptor;
                owner        = std::move(other.owner);
                borrowerPin  = std::move(other.borrowerPin);
                ownerBackend = std::exchange(other.ownerBackend, nullptr);
                ownerContext = std::exchange(other.ownerContext, nullptr);
                ownerAnchor  = std::exchange(other.ownerAnchor, std::weak_ptr<const void>{});
            }
            return *this;
        }
        bool IsValid() const noexcept
        {
            return image.IsValid();
        }
        ImageHandle GetHandle() const noexcept
        {
            return image;
        }
        // Imported graphs retain borrowerPin through CPU/GPU retirement.
        bool HasBorrowers() const noexcept
        {
            return borrowerPin && borrowerPin.use_count() > 1;
        }

    private:
        friend class FrameComposer;
        FramePersistentImage(ImageHandle                 value,
                             Image::Descriptor           desc,
                             std::shared_ptr<const void> ownerToken,
                             std::shared_ptr<const void> borrowPin,
                             const IRenderBackend       *backendOwner,
                             const IFrameContext        *contextOwner,
                             std::weak_ptr<const void>   anchorOwner)
            : image(value)
            , descriptor(desc)
            , owner(std::move(ownerToken))
            , borrowerPin(std::move(borrowPin))
            , ownerBackend(backendOwner)
            , ownerContext(contextOwner)
            , ownerAnchor(std::move(anchorOwner))
        {
        }
        ImageHandle                 image;
        Image::Descriptor           descriptor;
        std::shared_ptr<const void> owner;
        std::shared_ptr<const void> borrowerPin;
        const IRenderBackend       *ownerBackend = nullptr;
        const IFrameContext        *ownerContext = nullptr;
        std::weak_ptr<const void>   ownerAnchor;
    };
    struct FrameImportedImage {
        GraphImageHandle image;
        bool             initialized = false;
    };

    class FramePersistentBuffer {
    public:
        FramePersistentBuffer()                                         = default;
        FramePersistentBuffer(const FramePersistentBuffer &)            = default;
        FramePersistentBuffer &operator=(const FramePersistentBuffer &) = default;
        FramePersistentBuffer(FramePersistentBuffer &&other) noexcept
            : buffer(std::exchange(other.buffer, BufferHandle{}))
            , descriptor(other.descriptor)
            , owner(std::move(other.owner))
            , borrowerPin(std::move(other.borrowerPin))
            , ownerBackend(std::exchange(other.ownerBackend, nullptr))
            , ownerContext(std::exchange(other.ownerContext, nullptr))
            , ownerAnchor(std::exchange(other.ownerAnchor, std::weak_ptr<const void>{}))
        {
        }
        FramePersistentBuffer &operator=(FramePersistentBuffer &&other) noexcept
        {
            if (this != &other) {
                buffer       = std::exchange(other.buffer, BufferHandle{});
                descriptor   = other.descriptor;
                owner        = std::move(other.owner);
                borrowerPin  = std::move(other.borrowerPin);
                ownerBackend = std::exchange(other.ownerBackend, nullptr);
                ownerContext = std::exchange(other.ownerContext, nullptr);
                ownerAnchor  = std::exchange(other.ownerAnchor, std::weak_ptr<const void>{});
            }
            return *this;
        }
        bool IsValid() const noexcept
        {
            return buffer.IsValid();
        }
        BufferHandle GetHandle() const noexcept
        {
            return buffer;
        }
        uint64_t GetSize() const noexcept
        {
            return descriptor.size;
        }
        // Imported graphs retain borrowerPin through CPU/GPU retirement.
        bool HasBorrowers() const noexcept
        {
            return borrowerPin && borrowerPin.use_count() > 1;
        }

    private:
        friend class FrameComposer;
        FramePersistentBuffer(BufferHandle                value,
                              Buffer::Descriptor          desc,
                              std::shared_ptr<const void> ownerToken,
                              std::shared_ptr<const void> borrowPin,
                              const IRenderBackend       *backendOwner,
                              const IFrameContext        *contextOwner,
                              std::weak_ptr<const void>   anchorOwner)
            : buffer(value)
            , descriptor(desc)
            , owner(std::move(ownerToken))
            , borrowerPin(std::move(borrowPin))
            , ownerBackend(backendOwner)
            , ownerContext(contextOwner)
            , ownerAnchor(std::move(anchorOwner))
        {
        }
        BufferHandle                buffer;
        Buffer::Descriptor          descriptor;
        std::shared_ptr<const void> owner;
        std::shared_ptr<const void> borrowerPin;
        const IRenderBackend       *ownerBackend = nullptr;
        const IFrameContext        *ownerContext = nullptr;
        std::weak_ptr<const void>   ownerAnchor;
    };

    struct FrameImportedBuffer {
        GraphBufferHandle buffer;
        bool              initialized = false;
    };
    struct FrameImageStatisticsRequest {
        GraphImageHandle                 image;
        Name                             feature;
        ViewId                           view;
        Extent2D                         extent;
        std::vector<FrameStatisticValue> values;
    };

    struct ResolvedMeshDraw {
        std::vector<RasterVertexStream>    vertices;
        std::vector<RasterVertexAttribute> attributes;
        RasterIndexedDraw                  indexed;
        uint16_t                           vertexMask = 0;
    };

    struct ResolvedMaterialBinding {
        ShaderHandle                                       shader;
        MaterialRenderState                                renderState;
        uint64_t                                           instanceVersion    = 0;
        uint64_t                                           templateVersion    = 0;
        uint64_t                                           textureVersionHash = 0;
        bool                                               usesBindless       = false;
        GraphBufferHandle                                  paramBuffer;
        uint32_t                                           paramOffset        = 0;
        uint32_t                                           paramSize          = 0;
        uint32_t                                           uniformBinding     = 0;
        std::vector<std::pair<uint32_t, GraphImageHandle>> textures;
        std::vector<std::pair<uint32_t, SamplerHandle>>    samplers;
        SceneSurfaceFacts                                  surfaceFacts;
    };

    inline std::optional<FrameError> ValidateFullscreenPass(const FrameRasterPass &pass)
    {
        if (pass.draws.size() != 1)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Fullscreen requires one draw"};
        for (const auto &draw : pass.draws)
            if (!draw.vertices.empty() || draw.indexed || draw.indirect || draw.command.vertexCount != 3 || draw.command.instanceCount != 1 ||
                draw.command.firstVertex || draw.command.firstInstance)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Fullscreen requires a generated triangle"};
        return {};
    }

    class FrameGraphDeclarations {
    public:
        virtual ~FrameGraphDeclarations()                                                            = default;
        virtual std::variant<FrameError, GraphBufferHandle> CreateBuffer(const Buffer::Descriptor &) = 0;
        virtual std::variant<FrameError, GraphImageHandle>  CreateImage(const Image::Descriptor &)   = 0;
        virtual FrameOperationResult                        Copy(BufferCopyPass)                     = 0;
        virtual FrameOperationResult                        Copy(BufferImageCopyPass)                = 0;
        virtual FrameOperationResult                        Raster(FrameRasterPass)                  = 0;
        FrameOperationResult                                Fullscreen(FrameRasterPass pass)
        {
            if (auto error = ValidateFullscreenPass(pass))
                return std::move(*error);
            return Raster(std::move(pass));
        }
        virtual FrameOperationResult Compute(FrameComputePass)  = 0;
        virtual FrameOperationResult ClearImage(ClearImagePass) = 0;
        virtual FrameOperationResult Export(GraphBufferExport) = 0;
        virtual FrameOperationResult Export(GraphImageHandle)  = 0;
        // Imports a caller-owned persistent buffer handle; the graph validates it against backend metadata.
        virtual std::variant<FrameError, GraphBufferHandle>
        ImportBuffer(BufferHandle buffer, CopyBufferState initial, CopyBufferState final, bool initialized)
        {
            (void)buffer;
            (void)initial;
            (void) final;
            (void)initialized;
            return FrameError{FrameErrorCode::UNSUPPORTED, "External buffer import is unavailable"};
        }
    };

    inline FrameOperationResult SubmitFullscreen(FrameGraphDeclarations &graph, FrameRasterPass pass)
    {
        return graph.Fullscreen(std::move(pass));
    }

    // Resource resolution borrows the current prepared snapshot; it never exposes submission.
    class FrameGraphServices {
    public:
        virtual ~FrameGraphServices()                                                                            = default;
        virtual const FrameBuildInputs                     &GetInputs() const                                    = 0;
        virtual BackendCapabilities                         GetBackendCapabilities() const noexcept
        {
            return {};
        }
        virtual std::optional<Image::Descriptor>            GetImageDescriptor(GraphImageHandle) const noexcept
        {
            return {};
        }
        virtual bool                                        IsTransientImage(GraphImageHandle) const noexcept
        {
            return false;
        }
        virtual std::optional<FrameRenderTarget>            GetOutput(ViewportId) const                          = 0;
        virtual std::optional<GraphImageHandle>             ResolveViewOutput(ViewOutputRef) const               = 0;
        virtual std::optional<GraphImageHandle>             ResolveImage(const RenderResourceKey &) const        = 0;
        virtual std::variant<FrameError, ShaderHandle>      CreateShader(const RenderTechniqueData &)            = 0;
        virtual FrameOperationResult                        DestroyShader(ShaderHandle)
        {
            return FrameOperationComplete{};
        }
        virtual std::shared_ptr<const ShaderReflection>     GetShaderReflection(ShaderHandle) const noexcept
        {
            return {};
        }
        virtual std::shared_ptr<const ShaderParameterTable> GetShaderParameterTable(ShaderHandle) const noexcept
        {
            return {};
        }
        virtual std::variant<FrameError, SamplerHandle>     CreateSampler(const Sampler::Descriptor &)           = 0;
        virtual std::optional<BackendSamplerDesc>           GetSamplerDesc(SamplerHandle) const noexcept
        {
            return {};
        }
        virtual std::variant<FrameError, RasterBufferRange> Upload(std::span<const std::byte>, BufferUsageFlags, uint64_t alignment = 0) = 0;
        virtual std::variant<FrameError, RasterUniformBinding>
        WriteUniform(uint32_t set, uint32_t binding, std::span<const std::byte>, ShaderResourceType type = ShaderResourceType::UNIFORM_BUFFER) = 0;
        // Completes one raster parameter set; graph ranges still require Compile validation.
        virtual std::variant<FrameError, FrameBindingGroupUse>
        MaterializeParameters(ShaderHandle, uint32_t set, const ShaderParameterTransactionState &, RasterBindingDraft resources);
        // Builds and interns one raster binding group whose uniform bytes are already uploaded.
        virtual std::variant<FrameError, FrameBindingGroupUse>
        InternBindingGroup(ShaderHandle, uint32_t set, RasterBindingDraft resources);
        virtual uint64_t GetGraphId() const noexcept
        {
            return 0u;
        }
        virtual std::optional<uint16_t> ResolveMeshVertexMask(MeshResHandle, bool instanced = false) const noexcept
        {
            (void)instanced;
            return {};
        }
        virtual std::variant<FrameError, ResolvedMaterialBinding> ResolveMaterialBinding(MaterialInstanceResHandle,
                                                                                         Name                 tag,
                                                                                         uint16_t             vertexMask,
                                                                                         bool                 skinned,
                                                                                         const ShaderVariant *pipelineValues = nullptr)
        {
            (void)tag;
            (void)vertexMask;
            (void)skinned;
            (void)pipelineValues;
            return FrameError{FrameErrorCode::UNSUPPORTED, "Material binding resolution is unavailable"};
        }
        virtual std::variant<FrameError, ResolvedMeshDraw>
        ResolveMeshDraw(MeshResHandle, uint32_t lodIndex, uint32_t subMeshIndex, ShaderHandle shader, uint32_t instanceCount = 1u)
        {
            (void)lodIndex;
            (void)subMeshIndex;
            (void)shader;
            (void)instanceCount;
            return FrameError{FrameErrorCode::UNSUPPORTED, "Mesh draw resolution is unavailable"};
        }

    protected:
        static std::optional<FrameError> ValidateParameterResources(ShaderHandle,
                                                                    const ShaderReflection &,
                                                                    const ShaderParameterTable &,
                                                                    uint32_t,
                                                                    const ShaderParameterTransactionState &,
                                                                    const RasterBindingDraft &,
                                                                    FrameBindingGroupUse *outGroup = nullptr);
    };

    // Coordinator-only facets; all borrows expire when the feature callback returns.
    class FrameGraphBuildContext : public FrameGraphDeclarations, public FrameGraphServices {
    public:
        ~FrameGraphBuildContext() override = default;
        // RGBA8_UNORM diagnostic image, red-channel histogram and all-channel sums; no synchronous wait.
        virtual FrameOperationResult CollectImageStatistics(FrameImageStatisticsRequest)
        {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Asynchronous image statistics are unavailable"};
        }
        virtual std::variant<FrameError, FramePersistentImage> CreatePersistentImage(const Image::Descriptor &)
        {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Persistent feature images are unavailable"};
        }
        // Import anew in each graph; initialized reports whole-image readiness, while partial contents remain range-checked.
        // Contents follow accepted submission; imported ownership survives until the graph retires.
        virtual std::variant<FrameError, FrameImportedImage>
        ImportPersistentImage(const FramePersistentImage &, ImageLayout finalLayout = ImageLayout::SHADER_READ_ONLY)
        {
            (void)finalLayout;
            return FrameError{FrameErrorCode::UNSUPPORTED, "Persistent feature image import is unavailable"};
        }
        virtual std::variant<FrameError, FramePersistentBuffer> CreatePersistentBuffer(const Buffer::Descriptor &)
        {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Persistent feature buffers are unavailable"};
        }
        virtual std::variant<FrameError, FrameImportedBuffer>
        ImportPersistentBuffer(const FramePersistentBuffer &, CopyBufferState finalState = CopyBufferState::SHADER_READ)
        {
            (void)finalState;
            return FrameError{FrameErrorCode::UNSUPPORTED, "Persistent feature buffer import is unavailable"};
        }
    };

    // Base wrapper that forwards all FrameGraphBuildContext calls so restricted views only override intercepted ops.
    class ForwardingFrameGraphBuildContext : public FrameGraphBuildContext {
    public:
        explicit ForwardingFrameGraphBuildContext(FrameGraphBuildContext &target) : target(target)
        {
        }
        const FrameBuildInputs &GetInputs() const override
        {
            return target.GetInputs();
        }
        BackendCapabilities GetBackendCapabilities() const noexcept override
        {
            return target.GetBackendCapabilities();
        }
        std::optional<Image::Descriptor> GetImageDescriptor(GraphImageHandle image) const noexcept override
        {
            return target.GetImageDescriptor(image);
        }
        bool IsTransientImage(GraphImageHandle image) const noexcept override
        {
            return target.IsTransientImage(image);
        }
        std::optional<FrameRenderTarget> GetOutput(ViewportId id) const override
        {
            return target.GetOutput(id);
        }
        std::optional<GraphImageHandle> ResolveViewOutput(ViewOutputRef view) const override
        {
            return target.ResolveViewOutput(view);
        }
        std::optional<GraphImageHandle> ResolveImage(const RenderResourceKey &key) const override
        {
            return target.ResolveImage(key);
        }
        std::variant<FrameError, ShaderHandle> CreateShader(const RenderTechniqueData &data) override
        {
            return target.CreateShader(data);
        }
        FrameOperationResult DestroyShader(ShaderHandle shader) override
        {
            return target.DestroyShader(shader);
        }
        std::shared_ptr<const ShaderReflection> GetShaderReflection(ShaderHandle shader) const noexcept override
        {
            return target.GetShaderReflection(shader);
        }
        std::shared_ptr<const ShaderParameterTable> GetShaderParameterTable(ShaderHandle shader) const noexcept override
        {
            return target.GetShaderParameterTable(shader);
        }
        std::variant<FrameError, SamplerHandle> CreateSampler(const Sampler::Descriptor &desc) override
        {
            return target.CreateSampler(desc);
        }
        std::optional<BackendSamplerDesc> GetSamplerDesc(SamplerHandle sampler) const noexcept override
        {
            return target.GetSamplerDesc(sampler);
        }
        std::variant<FrameError, RasterBufferRange> Upload(std::span<const std::byte> bytes, BufferUsageFlags usage, uint64_t alignment = 0) override
        {
            return target.Upload(bytes, usage, alignment);
        }
        std::variant<FrameError, RasterUniformBinding>
        WriteUniform(uint32_t set, uint32_t binding, std::span<const std::byte> bytes, ShaderResourceType type = ShaderResourceType::UNIFORM_BUFFER) override
        {
            return target.WriteUniform(set, binding, bytes, type);
        }
        std::variant<FrameError, FrameBindingGroupUse>
        MaterializeParameters(ShaderHandle shader, uint32_t set, const ShaderParameterTransactionState &state, RasterBindingDraft resources) override
        {
            return target.MaterializeParameters(shader, set, state, std::move(resources));
        }
        std::variant<FrameError, FrameBindingGroupUse>
        InternBindingGroup(ShaderHandle shader, uint32_t set, RasterBindingDraft resources) override
        {
            return target.InternBindingGroup(shader, set, std::move(resources));
        }
        uint64_t GetGraphId() const noexcept override
        {
            return target.GetGraphId();
        }
        std::optional<uint16_t> ResolveMeshVertexMask(MeshResHandle mesh, bool instanced = false) const noexcept override
        {
            return target.ResolveMeshVertexMask(mesh, instanced);
        }
        std::variant<FrameError, ResolvedMaterialBinding> ResolveMaterialBinding(MaterialInstanceResHandle instance,
                                                                                 Name                      tag,
                                                                                 uint16_t                  vertexMask,
                                                                                 bool                      skinned,
                                                                                 const ShaderVariant      *pipelineValues = nullptr) override
        {
            return target.ResolveMaterialBinding(instance, tag, vertexMask, skinned, pipelineValues);
        }
        std::variant<FrameError, ResolvedMeshDraw> ResolveMeshDraw(MeshResHandle mesh,
                                                                   uint32_t      lodIndex,
                                                                   uint32_t      subMeshIndex,
                                                                   ShaderHandle  shader,
                                                                   uint32_t      instanceCount = 1u) override
        {
            return target.ResolveMeshDraw(mesh, lodIndex, subMeshIndex, shader, instanceCount);
        }
        std::variant<FrameError, GraphBufferHandle> CreateBuffer(const Buffer::Descriptor &desc) override
        {
            return target.CreateBuffer(desc);
        }
        std::variant<FrameError, GraphImageHandle> CreateImage(const Image::Descriptor &desc) override
        {
            return target.CreateImage(desc);
        }
        std::variant<FrameError, FramePersistentImage> CreatePersistentImage(const Image::Descriptor &desc) override
        {
            return target.CreatePersistentImage(desc);
        }
        std::variant<FrameError, FrameImportedImage>
        ImportPersistentImage(const FramePersistentImage &image, ImageLayout finalLayout = ImageLayout::SHADER_READ_ONLY) override
        {
            return target.ImportPersistentImage(image, finalLayout);
        }
        std::variant<FrameError, FramePersistentBuffer> CreatePersistentBuffer(const Buffer::Descriptor &desc) override
        {
            return target.CreatePersistentBuffer(desc);
        }
        std::variant<FrameError, FrameImportedBuffer>
        ImportPersistentBuffer(const FramePersistentBuffer &buffer, CopyBufferState finalState = CopyBufferState::SHADER_READ) override
        {
            return target.ImportPersistentBuffer(buffer, finalState);
        }
        FrameOperationResult CollectImageStatistics(FrameImageStatisticsRequest request) override
        {
            return target.CollectImageStatistics(std::move(request));
        }
        std::variant<FrameError, GraphBufferHandle>
        ImportBuffer(BufferHandle buffer, CopyBufferState initial, CopyBufferState final, bool initialized) override
        {
            return target.ImportBuffer(buffer, initial, final, initialized);
        }
        FrameOperationResult Copy(BufferCopyPass pass) override
        {
            return target.Copy(std::move(pass));
        }
        FrameOperationResult Copy(BufferImageCopyPass pass) override
        {
            return target.Copy(std::move(pass));
        }
        FrameOperationResult Raster(FrameRasterPass pass) override
        {
            return target.Raster(std::move(pass));
        }
        FrameOperationResult Compute(FrameComputePass pass) override
        {
            return target.Compute(std::move(pass));
        }
        FrameOperationResult ClearImage(ClearImagePass pass) override
        {
            return target.ClearImage(std::move(pass));
        }
        FrameOperationResult Export(GraphBufferExport value) override
        {
            return target.Export(value);
        }
        FrameOperationResult Export(GraphImageHandle value) override
        {
            return target.Export(value);
        }

    protected:
        FrameGraphBuildContext &target;
    };

    // Coordinator preparation precedes graph declarations and output acquisition.
    class FrameFeaturePrepareContext {
    public:
        virtual ~FrameFeaturePrepareContext()                                                    = default;
        virtual RendererInfo                           GetRendererInfo() const                   = 0;
        virtual const FrameBuildInputs                &GetInputs() const                         = 0;
        virtual std::variant<FrameError, ShaderHandle> CreateShader(const RenderTechniqueData &) = 0;
        virtual FrameOperationResult                   DestroyShader(ShaderHandle)
        {
            return FrameOperationComplete{};
        }
        virtual std::shared_ptr<const ShaderReflection> GetShaderReflection(ShaderHandle) const noexcept
        {
            return {};
        }
        virtual std::shared_ptr<const ShaderParameterTable> GetShaderParameterTable(ShaderHandle) const noexcept
        {
            return {};
        }
        // Caller-owned persistent backend buffer; destroy it after importing frames retire.
        virtual std::variant<FrameError, BufferHandle> CreatePersistentBuffer(const Buffer::Descriptor &)
        {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Persistent feature buffers are unavailable"};
        }
        virtual FrameOperationResult DestroyPersistentBuffer(BufferHandle)
        {
            return FrameOperationComplete{};
        }
        virtual FrameOperationResult WritePersistentBuffer(BufferHandle, uint64_t offset, std::span<const std::byte>)
        {
            (void)offset;
            return FrameError{FrameErrorCode::UNSUPPORTED, "Persistent host buffer writes are unavailable"};
        }
        virtual std::optional<BackendBufferDesc> GetBufferDesc(BufferHandle) const noexcept
        {
            return {};
        }
    };

    // Borrowed for the callback only; scene color/depth are owned by the scene feature.
    enum class SceneTemporalResponse : uint8_t { UNKNOWN, STABLE, REACTIVE, END };
    struct SceneRenderStageContext {
        const PreparedViewData &view;
        GraphImageHandle        color;
        GraphImageHandle        depth{};
        Extent2D                extent{};
        GraphImageHandle        temporalResponse;
        void                   *blackboard = nullptr;
    };

    class IRenderStageContributor;

    class ISceneRenderExtension {
    public:
        virtual ~ISceneRenderExtension() = default;
        virtual IRenderStageContributor *AsStageContributor() noexcept
        {
            return nullptr;
        }
        // Zero-RTTI capability query for pipeline-level extension interfaces (e.g. ISceneMediumProvider).
        virtual const void *QueryExtensionInterface(SceneExtensionTypeId interfaceId) const noexcept
        {
            (void)interfaceId;
            return nullptr;
        }
        virtual Name     GetName() const = 0;
        virtual uint32_t GetOrder() const
        {
            return 0;
        }
        virtual bool RequiresDepth() const
        {
            return true;
        }
        virtual bool RequiresSampledDepth() const
        {
            return false;
        }
        virtual bool SupportsReverseDepth() const
        {
            return false;
        }
        virtual SceneTemporalResponse GetTemporalResponse() const
        {
            return SceneTemporalResponse::UNKNOWN;
        }
        virtual FrameOperationResult Prepare(FrameFeaturePrepareContext &)
        {
            return FrameOperationComplete{};
        }
        virtual std::optional<RendererError> Validate(const FrameExtensionPayload &) const = 0;
        // Loaded scene attachments only; must not clear or retain borrowed state.
        virtual FrameOperationResult Build(FrameGraphBuildContext &, const SceneRenderStageContext &, const FrameExtensionPayload &) = 0;
        // Reads final current scene HDR after all color contributors, before temporal resolve/exposure/display.
        virtual FrameOperationResult MeasureSceneColor(FrameGraphBuildContext &, const SceneRenderStageContext &, const FrameExtensionPayload &)
        {
            return FrameOperationComplete{};
        }
        virtual void OnRetired()
        {
        }
    };

    // Registration/removal is coordinator-owned; unload waits for all plan CPU/GPU borrowers.
    class IFrameGraphFeature {
    public:
        virtual ~IFrameGraphFeature()                        = default;
        virtual Name                         GetName() const = 0;
        virtual std::optional<RendererError> Validate(const FrameExtensionPayload &) const
        {
            return {};
        }
        virtual FrameOperationResult Prepare(FrameFeaturePrepareContext &)
        {
            return FrameOperationComplete{};
        }
        // Coordinator-only; context borrows expire on return. No queue submission or live ECS mutation.
        virtual FrameOperationResult BuildView(FrameGraphBuildContext &, const PreparedViewData &)
        {
            return FrameOperationComplete{};
        }
        virtual FrameOperationResult BuildFrame(FrameGraphBuildContext &, const FrameExtensionPayload &) = 0;
        // Coordinator notification of accepted submission, not GPU completion. Rejected frames receive no notification.
        virtual void OnFrameSubmitted(uint64_t sequence)
        {
            (void)sequence;
        }
        virtual void OnFrameDiscarded(uint64_t sequence)
        {
            (void)sequence;
        }
        virtual void OnViewDestroyed(ViewId view)
        {
            (void)view;
        }
        virtual void OnSceneDestroyed(SceneId scene)
        {
            (void)scene;
        }
        virtual void OnEnabledChanged(bool enabled)
        {
            (void)enabled;
        }
        virtual bool SupportsSceneExtensions() const
        {
            return false;
        }
        // Runs on the coordinator after the final CPU/GPU/presentation borrower; release native caches here.
        virtual void OnRetired()
        {
        }
    };

} // namespace sky::aurora
