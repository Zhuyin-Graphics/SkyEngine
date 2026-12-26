// Linking implementation libraries would invalidate this public-contract boundary test.
#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/IRenderer.h>
#include <aurora/renderer/ISceneExtensionSnapshot.h>
#include <aurora/renderer/RenderResourceHandles.h>
#include <core/async/Completion.h>
#include <type_traits>

using namespace sky::aurora;

static_assert(!std::is_convertible_v<ViewId, ViewportId>);
static_assert(!std::is_convertible_v<SceneId, RenderEntityId>);
static_assert(!std::is_copy_constructible_v<FramePacket>);
static_assert(std::is_nothrow_move_constructible_v<FramePacket>);
static_assert(!std::is_copy_constructible_v<BackendCompiledFrame>);
static_assert(!std::is_copy_constructible_v<RecordedFrame>);
static_assert(!std::is_copy_constructible_v<FrameCompileResult>);
static_assert(!std::is_copy_constructible_v<FrameCollectResult>);
static_assert(std::is_abstract_v<IRenderer>);
static_assert(std::is_abstract_v<IRendererProvider>);
static_assert(std::is_abstract_v<IRenderBackend>);
static_assert(std::is_abstract_v<IFrameContext>);
static_assert(std::is_abstract_v<FrameGraphDeclarations>);
static_assert(std::is_abstract_v<FrameGraphServices>);
static_assert(std::is_base_of_v<FrameGraphDeclarations, FrameGraphBuildContext>);
static_assert(std::is_base_of_v<FrameGraphServices, FrameGraphBuildContext>);
static_assert(std::is_const_v<std::remove_reference_t<decltype(std::declval<FrozenFrameGraph &>().GetData())>>);
static_assert(std::is_abstract_v<sky::ICompletion>);

static_assert(VulkanConfig{}.dynamicRendering);
static_assert(RendererInitInfo{}.vulkan.dynamicRendering);
static_assert(!std::is_convertible_v<MeshResHandle, TextureResHandle>);
static_assert(!std::is_convertible_v<MaterialTemplateResHandle, MaterialInstanceResHandle>);
static_assert(std::is_abstract_v<ISceneExtensionSnapshot>);
static_assert(MakeSceneExtensionTypeId("aurora.test.a") != MakeSceneExtensionTypeId("aurora.test.b"));
static_assert(static_cast<uint8_t>(ResidencyState::END) == 5u);
static_assert(static_cast<uint8_t>(ResidencyState::END) > static_cast<uint8_t>(ResidencyState::FAILED));
static_assert(static_cast<uint8_t>(FallbackTextureKind::END) == 4u);

// Compile-time checks confirming removed legacy fields and methods stay absent from public contracts.
template <typename T>
concept HasEpochField = requires(const T &v) { v.epoch; };
template <typename T>
concept HasDeviceEpochField = requires(const T &v) { v.deviceEpoch; };
template <typename T>
concept HasGetDeviceEpoch = requires(const T &v) { v.GetDeviceEpoch(); };
template <typename T>
concept HasAttachMethod = requires(T &v) { v.Attach(); };
template <typename T>
concept HasDetachMethod = requires(T &v) { v.Detach(); };
template <typename T>
concept HasOnDeviceReset = requires(T &v) { v.OnDeviceReset(); };
template <typename T>
concept HasSetUploadCompletionNotify = requires(T &v) { v.SetUploadCompletionNotify(std::function<void()>{}); };

static_assert(!HasEpochField<BufferHandle>);
static_assert(!HasEpochField<ImageHandle>);
static_assert(!HasEpochField<BackendFrameSlot>);
static_assert(!HasDeviceEpochField<RendererInfo>);
static_assert(!HasGetDeviceEpoch<IRenderBackend>);
static_assert(!HasSetUploadCompletionNotify<IRenderBackend>);
static_assert(!HasAttachMethod<IFrameContext>);
static_assert(!HasDetachMethod<IFrameContext>);
static_assert(!HasOnDeviceReset<IRenderStageContributor>);
static_assert(std::is_same_v<FrameSubmitResult, std::variant<SubmissionRejected, SubmissionAccepted>>);

struct ContractSnapshotA final : SceneExtensionSnapshot<ContractSnapshotA, MakeSceneExtensionTypeId("aurora.contract.a")> {
    uint32_t value = 42;
};
struct ContractSnapshotB final : SceneExtensionSnapshot<ContractSnapshotB, MakeSceneExtensionTypeId("aurora.contract.b")> {
    uint32_t value = 7;
};

PacketSubmitResult SubmitPacket(IRenderer &renderer, std::unique_ptr<FramePacket> &packet)
{
    return renderer.TrySubmit(packet);
}

FrameCompileResult CompileGraph(IFrameContext &context, const BackendFrameSlot &slot, std::shared_ptr<const FrozenFrameGraph> graph)
{
    return context.Compile(slot, std::move(graph));
}

int main()
{
    FramePacket          packet;
    PreparedFrame        prepared;
    FrameBuildInputs     inputs;
    RendererCreateResult create;
    BackendFrameSlot     slot;
    (void)slot;

    RenderResourceHandlePool pool;
    const auto               tex = pool.AllocateTexture();
    if (!tex.IsValid() || !pool.RecycleTexture(tex))
        return 1;
    FrameExtensionPayload ext;
    ext.feature  = sky::Name("contract.ext");
    ext.snapshot = std::make_shared<const ContractSnapshotA>();
    const std::array<FrameExtensionPayload, 1> payloads{ext};
    const auto *matched    = FindExtensionSnapshot<ContractSnapshotA>(payloads, sky::Name("contract.ext"));
    const auto *mismatched = FindExtensionSnapshot<ContractSnapshotB>(payloads, sky::Name("contract.ext"));
    if (!matched || matched->value != 42u || mismatched != nullptr)
        return 2;
    return 0;
}
