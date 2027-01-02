#include "RendererRuntimeTestSupport.h"
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/SceneMedium.h>

TEST_P(RendererRuntimeFeatureTest, ProbeEquivalentWorldGeometryAcrossLocalScales)
{
    CheckGiLocalScale(SceneGiMethod::PROBES);
}

TEST_P(RendererRuntimeFeatureTest, VctEquivalentWorldGeometryAcrossLocalScales)
{
    CheckGiLocalScale(SceneGiMethod::VCT);
}

TEST_P(RendererRuntimeFeatureTest, VctProbeCacheEquivalentWorldGeometryAcrossLocalScales)
{
    CheckGiLocalScale(SceneGiMethod::VCT_PROBES);
}

TEST_P(RendererRuntimeFeatureTest, DynamicGiOffscreenBounceLightAndOccluderChanges)
{
    constexpr uint32_t size = 64;
    ASSERT_TRUE(renderer->SetGpuProfilingEnabled(true));
    struct CompilerScope {
        ShaderCompilerSlang compiler;
        IShaderCompiler    *previous = ShaderCompilerFactory::Get().GetCompiler();
        CompilerScope()
        {
            ShaderCompilerFactory::Get().Register(&compiler);
        }
        ~CompilerScope()
        {
            ShaderCompilerFactory::Get().Register(previous);
        }
    } compiler;
    const ShaderTechnique technique{.vertex   = {.relativePath = "aurora/materials/Lit.slang", .entry = "VSMain"},
                                    .fragment = {.relativePath = "aurora/materials/Lit.slang", .entry = "FSMain"}};
    const auto            compiled = CompileShaderTechnique(*TestShaderSources(), renderer->GetInfo().backend, technique);
    ASSERT_TRUE(std::holds_alternative<RenderTechniqueData>(compiled));
    auto program = std::get<RenderTechniqueData>(compiled);
    ASSERT_TRUE(program.vertex && program.fragment);
    program.depth.test         = true;
    program.depth.write        = true;
    const auto publishMaterial = [&](uint32_t id, const Vector4 &color, uint64_t rev = 1) {
        (void)PublishMaterialResource(Key(id, rev), TestSceneMaterial(program, color));
    };
    auto packet = Scene();
    for (auto &command : packet->commands)
        if (auto *output = std::get_if<CreateViewport>(&command))
            output->desc.extent = {size, size};
    const auto capture = [&](const char *label, uint64_t frame) {
        if (!std::getenv("SKY_GI_CAPTURE"))
            return;
        const auto *pixels = Pixels(frame, viewport);
        ASSERT_TRUE(pixels);
        constexpr char hex[] = "0123456789abcdef";
        std::string    bytes;
        bytes.reserve(pixels->bytes.size() * 2);
        for (const uint8_t value : pixels->bytes) {
            bytes.push_back(hex[value >> 4]);
            bytes.push_back(hex[value & 15]);
        }
        RecordProperty(label, bytes);
        RecordProperty("capture_size", int(size));
    };
    TestEntity receiver;
    receiver.mesh        = {Key(1201), 1};
    receiver.material    = {Key(1301), 1};
    receiver.world.v[14] = .5f;
    TestEntity bounce    = receiver;
    bounce.material      = {Key(1302), 1};
    bounce.world.v[0]    = -4;
    bounce.world.v[5]    = -4;
    bounce.world.v[10]   = -1;
    bounce.world.v[14]   = -1;
    TestEntity blocker   = receiver;
    blocker.material     = {Key(1303), 1};
    blocker.world.v[0] = blocker.world.v[5] = 4;
    blocker.world.v[12]                     = 10;
    blocker.world.v[14]                     = -.25f;
    RenderLightDesc light{{1, 1, 1}, 1, 0, RenderLightKind::DIRECTIONAL, {0, 0, -1}};
    packet->commands.emplace_back(receiver.Create({scene, {0, 1}}));
    packet->commands.emplace_back(bounce.Create({scene, {1, 1}}));
    packet->commands.emplace_back(blocker.Create({scene, {2, 1}}));
    packet->commands.emplace_back(CreateRenderEntity{{scene, {3, 1}}, RenderIdentityMatrix(), {}, std::nullopt, nullptr, light});
    (void)PublishMeshResource(Key(1201), Mesh());
    publishMaterial(1301, {1, 1, 1, 1});
    publishMaterial(1302, {1, .02f, .02f, 1});
    publishMaterial(1303, {0, 0, 0, 1});
    SceneViewSettings settings;
    settings.gi.origin  = {-.75f, -.75f, -.5f};
    settings.gi.spacing = .5f;
    settings.gi.countX = settings.gi.countY = 4;
    settings.gi.countZ                      = 3;
    settings.gi.raysPerProbe                = 256;
    settings.gi.probesPerFrame              = 48;
    settings.gi.maxDistance                 = 16;
    settings.gi.normalBias                  = .05f;
    settings.gi.historyWeight               = 0;
    packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
    Submit(std::move(packet));
    Complete(sequence, 60s);
    const auto render = [&] {
        auto frame = Packet();
        frame->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
        frame->readbacks.push_back(viewport);
        Submit(std::move(frame));
        Complete(sequence, 60s);
    };
    render();
    const auto baseline = sequence;
    settings.gi.enabled = true;
    settings.gi.debug   = SceneGiDebug::INDIRECT_ONLY;
    render();
    const auto first = sequence;
    render();
    const auto second = sequence;
    ASSERT_TRUE(Pixels(baseline, viewport));
    ASSERT_TRUE(Pixels(first, viewport));
    ASSERT_TRUE(Pixels(second, viewport));
    const size_t center = ((size / 2) * size + size / 2) * 4;
    const int    red    = Pixels(second, viewport)->bytes[center];
    EXPECT_GT(red, Pixels(baseline, viewport)->bytes[center] + 8);
    EXPECT_LT(red, 250);
    EXPECT_GT(red, 4 * Pixels(second, viewport)->bytes[center + 1]);
    for (const auto &event : events)
        if (const auto *complete = std::get_if<FrameCompleted>(&event); complete && complete->sequence == second) {
            const auto *profile = std::get_if<FrameGpuProfile>(&complete->gpuProfile);
            ASSERT_TRUE(profile);
            for (const auto &interval : profile->intervals)
                if (interval.label.starts_with("scene.gi."))
                    RecordProperty(interval.label, std::to_string(interval.milliseconds));
        }
    RecordProperty("bounce_red", red);
    capture("baseline_rgba8", baseline);
    capture("bounce_rgba8", second);
    blocker.world.v[12] = 0;
    auto changed        = Packet({SetRenderTransform{{scene, {2, 1}}, blocker.world, 1}});
    changed->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
    changed->readbacks.push_back(viewport);
    Submit(std::move(changed));
    Complete(sequence, 60s);
    ASSERT_TRUE(Pixels(sequence, viewport));
    EXPECT_LT(Pixels(sequence, viewport)->bytes[center], std::max(3, red / 3));
    RecordProperty("occluded_red", int(Pixels(sequence, viewport)->bytes[center]));
    capture("occluded_rgba8", sequence);
    light.intensity     = 0;
    blocker.world.v[12] = 10;
    changed             = Packet({SetRenderLight{{scene, {3, 1}}, light, 1}, SetRenderTransform{{scene, {2, 1}}, blocker.world, 2}});
    changed->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
    changed->readbacks.push_back(viewport);
    Submit(std::move(changed));
    Complete(sequence, 60s);
    Pixel(sequence, viewport, size / 2, size / 2, {0, 0, 0});

    light.intensity = 1;
    const SceneId    otherScene{1, 1};
    const ViewId     otherView{1, 1};
    const ViewportId otherOutput{1, 1};
    changed = Packet({SetRenderLight{{scene, {3, 1}}, light, 2}, CreateScene{otherScene, {}}, CreateViewport{otherOutput, {.extent = {size, size}}},
                      CreateView{otherView, {.scene = otherScene, .output = otherOutput}}, receiver.Create({otherScene, {0, 1}})});
    changed->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
    changed->extensions.push_back(SceneViewInput(Name("aurora.scene"), otherOutput, settings));
    changed->readbacks = {viewport, otherOutput};
    Submit(std::move(changed));
    Complete(sequence, 60s);
    ASSERT_TRUE(Pixels(sequence, viewport));
    EXPECT_GT(Pixels(sequence, viewport)->bytes[center], 8);
    Pixel(sequence, otherOutput, size / 2, size / 2, {0, 0, 0});

    settings.gi.enabled = false;
    render();
    ASSERT_TRUE(Pixels(sequence, viewport));
    EXPECT_EQ(Pixels(sequence, viewport)->bytes, Pixels(baseline, viewport)->bytes);
    settings.gi.enabled       = true;
    settings.gi.historyWeight = .99f;
    light.intensity           = 0;
    changed                   = Packet({SetRenderLight{{scene, {3, 1}}, light, 3}});
    changed->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
    changed->readbacks.push_back(viewport);
    Submit(std::move(changed));
    Complete(sequence, 60s);
    Pixel(sequence, viewport, size / 2, size / 2, {0, 0, 0});

    light.intensity      = 1;
    settings.gi.origin.x = 100;
    changed              = Packet({SetRenderLight{{scene, {3, 1}}, light, 4}});
    changed->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
    changed->readbacks.push_back(viewport);
    Submit(std::move(changed));
    Complete(sequence, 60s);
    Pixel(sequence, viewport, size / 2, size / 2, {0, 0, 0});

    settings.gi.origin         = {-.75f, -.75f, -.5f};
    settings.gi.probesPerFrame = 1;
    render();
    Pixel(sequence, viewport, size / 2, size / 2, {0, 0, 0});
    settings.gi.probesPerFrame = 48;
    render();
    ASSERT_TRUE(Pixels(sequence, viewport));
    EXPECT_GT(Pixels(sequence, viewport)->bytes[center], 8);

    auto customProgram = CompileHostRaster(renderer->GetInfo(), "#include <aurora/materials/Lit.slang>\n");
    ASSERT_TRUE(customProgram.vertex && customProgram.fragment);
    customProgram.depth       = program.depth;
    customProgram.depth.write = false;
    (void)PublishMaterialResource(Key(1304), TestSceneMaterial(customProgram, {1, 0, 0, 1}));
    bounce.material = {Key(1304), 1};
    changed         = Packet({SetRenderMesh{{scene, {1, 1}}, bounce.MeshDesc(), 1}});
    bool rejected   = false;
    for (uint32_t attempt = 0; attempt < 3 && !rejected; ++attempt) {
        if (!changed)
            changed = Packet();
        changed->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
        Submit(std::move(changed));
        ASSERT_TRUE(Until(
            [&] {
                return std::ranges::any_of(events, [&](const auto &event) {
                    const auto *failed    = std::get_if<RendererFailure>(&event);
                    const auto *completed = std::get_if<FrameCompleted>(&event);
                    return (failed && failed->packetSequence == sequence) || (completed && completed->sequence == sequence);
                });
            },
            60s));
        for (const auto &event : events)
            if (const auto *failed = std::get_if<RendererFailure>(&event); failed && failed->packetSequence == sequence) {
                EXPECT_NE(failed->error.message.find("eligible opaque surface"), std::string::npos);
                rejected = true;
            }
    }
    ASSERT_TRUE(rejected);
    events.clear();
    bounce.material           = {Key(1302), 1};
    settings.gi.historyWeight = 0;
    changed                   = Packet({SetRenderMesh{{scene, {1, 1}}, bounce.MeshDesc(), 2}});
    changed->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
    changed->readbacks.push_back(viewport);
    Submit(std::move(changed));
    Complete(sequence, 60s);
    ASSERT_TRUE(Pixels(sequence, viewport));
    EXPECT_GT(Pixels(sequence, viewport)->bytes[center], 8);
    if (!std::getenv("SKY_GI_BENCHMARK"))
        return;

    struct GeometryProbe final : IFrameGraphFeature {
        std::atomic<uint32_t> triangles{0};
        std::atomic<float>    bounceX{0};
        Name                  GetName() const override
        {
            return Name("gi.benchmark.geometry");
        }
        FrameOperationResult BuildFrame(FrameGraphBuildContext &, const FrameExtensionPayload &) override
        {
            return FrameOperationComplete{};
        }
        FrameOperationResult BuildView(FrameGraphBuildContext &context, const PreparedViewData &prepared) override
        {
            if (prepared.id != view)
                return FrameOperationComplete{};
            const auto &resolver = context.GetInputs().sceneGeometry;
            if (!resolver)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Benchmark requires scene geometry"};
            const auto resolved = resolver->Resolve(prepared.sceneGeometry);
            if (const auto *error = std::get_if<RendererError>(&resolved))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, error->message};
            uint32_t count = 0;
            for (const auto &instance : std::get<std::vector<ResolvedSceneGeometry>>(resolved)) {
                count += instance.geometry->views[instance.instance.subMesh].numTris;
                if (instance.instance.entity.entity.index == 1)
                    bounceX.store(instance.instance.world.v[12]);
            }
            triangles.store(count);
            return FrameOperationComplete{};
        }
    };
    auto geometryProbe = std::make_shared<GeometryProbe>();
    changed            = Packet();
    changed->featureCommands.push_back(RegisterRenderFeature{{62, 1}, geometryProbe->GetName(), geometryProbe});
    changed->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
    Submit(std::move(changed));
    Complete(sequence, 60s);
    benchmarkPolling = true;

    settings.gi.historyWeight = 0;
    settings.gi.origin        = {-1.75f, -.75f, -.5f};
    settings.gi.countX = settings.gi.countZ = 8;
    settings.gi.countY                      = 4;
    settings.gi.raysPerProbe = settings.gi.probesPerFrame = 64;
    const auto grid                                       = [&](uint32_t subdivisions) -> MeshGeometryData {
        std::vector<Vector3>  positions;
        std::vector<uint32_t> indices;
        for (uint32_t y = 0; y <= subdivisions; ++y)
            for (uint32_t x = 0; x <= subdivisions; ++x)
                positions.push_back({-.8f + 1.6f * x / subdivisions, -.8f + 1.6f * y / subdivisions, 0});
        for (uint32_t y = 0; y < subdivisions; ++y)
            for (uint32_t x = 0; x < subdivisions; ++x) {
                const uint32_t a = y * (subdivisions + 1) + x, b = a + subdivisions + 1;
                indices.insert(indices.end(), {a, b, a + 1, a + 1, b, b + 1});
            }
        auto built = MeshBuilder().SetPositions(positions).SetIndices(indices).Build();
        EXPECT_TRUE(std::holds_alternative<MeshGeometryData>(built));
        return std::holds_alternative<MeshGeometryData>(built) ? std::get<MeshGeometryData>(std::move(built)) : MeshGeometryData{};
    };
    uint64_t transformRevision = 10;
    for (const uint32_t subdivisions : {1u, 16u, 64u, 128u}) {
        const auto meshKey = Key(1400 + subdivisions);
        (void)PublishMeshResource(meshKey, grid(subdivisions));
        receiver.mesh = bounce.mesh = blocker.mesh = {meshKey, 1};
        changed                                    = Packet({SetRenderMesh{{scene, {0, 1}}, receiver.MeshDesc(), ++transformRevision},
                                                             SetRenderMesh{{scene, {1, 1}}, bounce.MeshDesc(), ++transformRevision},
                                                             SetRenderMesh{{scene, {2, 1}}, blocker.MeshDesc(), ++transformRevision}});
        changed->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
        Submit(std::move(changed));
        Complete(sequence, 60s);
        for (uint32_t mode = 0; mode < (subdivisions == 64 ? 3u : 2u); ++mode) {
            const bool moving          = mode == 1;
            settings.gi.raysPerProbe   = mode == 2 ? 256 : 64;
            settings.gi.probesPerFrame = mode == 2 ? 256 : 64;
            std::vector<double> gpu, wall;
            for (uint32_t sample = 0; sample < 24; ++sample) {
                events.clear();
                auto frame = Packet();
                if (moving) {
                    bounce.world.v[12] = sample % 2 ? .05f : 0;
                    frame->commands.emplace_back(SetRenderTransform{{scene, {1, 1}}, bounce.world, ++transformRevision});
                }
                frame->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
                const auto start = std::chrono::steady_clock::now();
                Submit(std::move(frame));
                Complete(sequence, 60s);
                const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                ASSERT_EQ(geometryProbe->triangles.load(), subdivisions * subdivisions * 6);
                ASSERT_FLOAT_EQ(geometryProbe->bounceX.load(), bounce.world.v[12]);
                if (sample < 4)
                    continue;
                double   total     = 0;
                uint32_t intervals = 0;
                for (const auto &event : events)
                    if (const auto *complete = std::get_if<FrameCompleted>(&event); complete && complete->sequence == sequence) {
                        const auto *profile = std::get_if<FrameGpuProfile>(&complete->gpuProfile);
                        ASSERT_TRUE(profile);
                        for (const auto &interval : profile->intervals)
                            if (interval.label == "scene.gi.trace" || interval.label == "scene.gi.integrate") {
                                total += interval.milliseconds;
                                ++intervals;
                            }
                    }
                ASSERT_EQ(intervals, 2u);
                gpu.push_back(total);
                wall.push_back(elapsed);
            }
            std::ranges::sort(gpu);
            std::ranges::sort(wall);
            const std::string label = "bench_" + std::to_string(subdivisions * subdivisions * 6) +
                                      (moving      ? "_moving"
                                       : mode == 2 ? "_high"
                                                   : "_static");
            RecordProperty(label + "_gpu_median_ms", std::to_string(gpu[gpu.size() / 2]));
            RecordProperty(label + "_gpu_p95_ms", std::to_string(gpu[18]));
            RecordProperty(label + "_wall_median_ms", std::to_string(wall[wall.size() / 2]));
            RecordProperty(label + "_wall_p95_ms", std::to_string(wall[18]));
        }
    }
    benchmarkPolling = false;
}

TEST_P(RendererRuntimeFeatureTest, VctIncrementalMatchesFullRebuildAndRecoversAfterRejectedFrames)
{
    constexpr uint32_t size = 64;
    ASSERT_TRUE(renderer->SetGpuProfilingEnabled(true));
    struct CompilerScope {
        ShaderCompilerSlang compiler;
        IShaderCompiler    *previous = ShaderCompilerFactory::Get().GetCompiler();
        CompilerScope()
        {
            ShaderCompilerFactory::Get().Register(&compiler);
        }
        ~CompilerScope()
        {
            ShaderCompilerFactory::Get().Register(previous);
        }
    } compiler;
    const ShaderTechnique technique{.vertex   = {.relativePath = "aurora/materials/Lit.slang", .entry = "VSMain"},
                                    .fragment = {.relativePath = "aurora/materials/Lit.slang", .entry = "FSMain"}};
    const auto            compiled = CompileShaderTechnique(*TestShaderSources(), renderer->GetInfo().backend, technique);
    ASSERT_TRUE(std::holds_alternative<RenderTechniqueData>(compiled));
    auto program = std::get<RenderTechniqueData>(compiled);
    ASSERT_TRUE(program.vertex && program.fragment);
    program.depth.test         = true;
    program.depth.write        = true;
    const auto publishMaterial = [&](uint32_t id, const Vector4 &color, uint64_t rev = 1) {
        (void)PublishMaterialResource(Key(id, rev), TestSceneMaterial(program, color));
    };
    auto packet = Scene();
    for (auto &command : packet->commands)
        if (auto *output = std::get_if<CreateViewport>(&command))
            output->desc.extent = {size, size};
    const auto capture = [&](const char *label, uint64_t frame) {
        if (!std::getenv("SKY_GI_CAPTURE"))
            return;
        const auto *pixels = Pixels(frame, viewport);
        ASSERT_TRUE(pixels);
        constexpr char hex[] = "0123456789abcdef";
        std::string    bytes;
        bytes.reserve(pixels->bytes.size() * 2);
        for (const uint8_t value : pixels->bytes) {
            bytes.push_back(hex[value >> 4]);
            bytes.push_back(hex[value & 15]);
        }
        RecordProperty(label, bytes);
        RecordProperty("capture_size", int(size));
    };
    TestEntity receiver;
    receiver.mesh        = {Key(1201), 1};
    receiver.material    = {Key(1301), 1};
    receiver.world.v[14] = .5f;
    TestEntity bounce    = receiver;
    bounce.material      = {Key(1302), 1};
    bounce.world.v[0]    = -4;
    bounce.world.v[5]    = -4;
    bounce.world.v[10]   = -1;
    bounce.world.v[14]   = -1;
    TestEntity blocker   = receiver;
    blocker.material     = {Key(1303), 1};
    blocker.world.v[0] = blocker.world.v[5] = 4;
    blocker.world.v[12]                     = 10;
    blocker.world.v[14]                     = -.25f;
    RenderLightDesc light{{1, 1, 1}, 1, 0, RenderLightKind::DIRECTIONAL, {0, 0, -1}};
    packet->commands.emplace_back(receiver.Create({scene, {0, 1}}));
    packet->commands.emplace_back(bounce.Create({scene, {1, 1}}));
    packet->commands.emplace_back(blocker.Create({scene, {2, 1}}));
    packet->commands.emplace_back(CreateRenderEntity{{scene, {3, 1}}, RenderIdentityMatrix(), {}, std::nullopt, nullptr, light});
    (void)PublishMeshResource(Key(1201), Mesh());
    publishMaterial(1301, {1, 1, 1, 1});
    publishMaterial(1302, {1, .02f, .02f, 1});
    publishMaterial(1303, {0, 0, 0, 1});
    SceneViewSettings settings;
    settings.gi.origin        = {-4, -4, -2};
    settings.gi.method        = SceneGiMethod::VCT;
    settings.gi.vctResolution = 32;
    settings.gi.spacing       = 1;
    settings.gi.countX = settings.gi.countY = 9;
    settings.gi.countZ                      = 5;
    settings.gi.raysPerProbe                = 256;
    settings.gi.probesPerFrame              = 48;
    settings.gi.maxDistance                 = 16;
    settings.gi.normalBias                  = .05f;
    settings.gi.historyWeight               = 0;
    packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
    Submit(std::move(packet));
    Complete(sequence, 60s);
    const auto render = [&] {
        auto frame = Packet();
        frame->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
        frame->readbacks.push_back(viewport);
        Submit(std::move(frame));
        Complete(sequence, 60s);
    };

    render();
    ASSERT_TRUE(Pixels(sequence, viewport));
    const auto baseline = Pixels(sequence, viewport)->bytes;
    settings.gi.enabled = true;
    settings.gi.debug   = SceneGiDebug::INDIRECT_ONLY;
    render();
    render();
    ASSERT_TRUE(Pixels(sequence, viewport));
    const size_t center  = ((size / 2) * size + size / 2) * 4;
    const auto   initial = Pixels(sequence, viewport)->bytes;
    const int    red     = initial[center];
    EXPECT_GT(red, 8);
    EXPECT_GT(red, 3 * initial[center + 1]);
    RecordProperty("vct_bounce_red", red);
    capture("vct_bounce_rgba8", sequence);
    const auto reference = [&] {
        ASSERT_TRUE(Pixels(sequence, viewport));
        const auto incremental         = Pixels(sequence, viewport)->bytes;
        settings.gi.vctForceFullUpdate = 1;
        render();
        ASSERT_TRUE(Pixels(sequence, viewport));
        EXPECT_EQ(incremental, Pixels(sequence, viewport)->bytes);
        settings.gi.vctForceFullUpdate = 0;
    };
    reference();
    render();
    for (const auto &event : events)
        if (const auto *complete = std::get_if<FrameCompleted>(&event); complete && complete->sequence == sequence) {
            const auto *profile = std::get_if<FrameGpuProfile>(&complete->gpuProfile);
            ASSERT_TRUE(profile);
            for (const auto &interval : profile->intervals)
                EXPECT_FALSE(interval.label.starts_with("scene.vct."));
        }
    uint64_t   revision = 1;
    const auto move     = [&](float x) {
        blocker.world.v[12] = x;
        auto changed        = Packet({SetRenderTransform{{scene, {2, 1}}, blocker.world, revision++}});
        changed->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
        changed->readbacks.push_back(viewport);
        Submit(std::move(changed));
        Complete(sequence, 60s);
    };
    move(0);
    ASSERT_TRUE(Pixels(sequence, viewport));
    EXPECT_LT(Pixels(sequence, viewport)->bytes[center], std::max(3, red / 2));
    capture("vct_occluded_rgba8", sequence);
    reference();
    move(10);
    ASSERT_TRUE(Pixels(sequence, viewport));
    EXPECT_EQ(initial, Pixels(sequence, viewport)->bytes);
    reference();
    move(0);
    auto removed = Packet({DestroyRenderEntity{{scene, {2, 1}}}});
    removed->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
    removed->readbacks.push_back(viewport);
    Submit(std::move(removed));
    Complete(sequence, 60s);
    ASSERT_TRUE(Pixels(sequence, viewport));
    EXPECT_EQ(initial, Pixels(sequence, viewport)->bytes);
    reference();
    for (uint32_t fault = 0; fault < (info.backend == API::VULKAN ? 2u : 1u); ++fault) {
        light.intensity = 0;
        auto rejected   = Packet({SetRenderLight{{scene, {3, 1}}, light, revision++}});
        rejected->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
        rejected->readbacks.push_back(viewport);
        events.clear();
        const auto waitFailure = [&] {
            ASSERT_TRUE(Until([&] { return Find<RendererFailure>() != nullptr; }, 60s));
            EXPECT_FALSE(Pixels(sequence, viewport));
            EXPECT_EQ(renderer->GetState(), RendererState::RUNNING);
        };
        if (fault == 0) {
            EncodeFault injection(*Instance::Get()->GetDevice());
            Submit(std::move(rejected));
            waitFailure();
            EXPECT_TRUE(injection.triggered);
        } else {
            SubmitFault injection(*static_cast<VulkanDevice *>(Instance::Get()->GetDevice()));
            Submit(std::move(rejected));
            waitFailure();
            EXPECT_TRUE(injection.triggered);
        }
        events.clear();
        render();
        Pixel(sequence, viewport, size / 2, size / 2, {0, 0, 0});
        reference();
        light.intensity = 1;
        auto restored   = Packet({SetRenderLight{{scene, {3, 1}}, light, revision++}});
        restored->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
        restored->readbacks.push_back(viewport);
        Submit(std::move(restored));
        Complete(sequence, 60s);
        ASSERT_TRUE(Pixels(sequence, viewport));
        EXPECT_EQ(initial, Pixels(sequence, viewport)->bytes);
    }
    settings.gi.enabled = false;
    render();
    ASSERT_TRUE(Pixels(sequence, viewport));
    // The original direct-only image remains the expected output after GI is disabled.
    EXPECT_EQ(Pixels(sequence, viewport)->bytes, baseline);
    settings.gi.enabled = true;
    render();
    ASSERT_TRUE(Pixels(sequence, viewport));
    EXPECT_EQ(initial, Pixels(sequence, viewport)->bytes);
    settings.gi.vctResolution = 64;
    render();
    reference();
    capture("vct64_bounce_rgba8", sequence);
    settings.gi.method         = SceneGiMethod::PROBES;
    settings.gi.probesPerFrame = 4096;
    render();
    ASSERT_TRUE(Pixels(sequence, viewport));
    settings.gi.method = SceneGiMethod::VCT;
    render();
    reference();
    publishMaterial(1302, {.02f, 1, .02f, 1}, 2);
    bounce.material = {Key(1302, 2), 1};
    auto recolored  = Packet({SetRenderMesh{{scene, {1, 1}}, bounce.MeshDesc(), revision++}});
    recolored->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
    Submit(std::move(recolored));
    Complete(sequence, 60s);
    render();
    ASSERT_TRUE(Pixels(sequence, viewport));
    EXPECT_GT(Pixels(sequence, viewport)->bytes[center + 1], 3 * Pixels(sequence, viewport)->bytes[center]);
    reference();
    const auto greenImage = Pixels(sequence, viewport)->bytes;
    publishMaterial(1305, {1, .02f, .02f, 1});
    auto overlap     = bounce;
    overlap.material = {Key(1305), 1};
    auto added       = Packet({overlap.Create({scene, {4, 1}})});
    added->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
    Submit(std::move(added));
    Complete(sequence, 60s);
    render();
    ASSERT_TRUE(Pixels(sequence, viewport));
    EXPECT_GT(Pixels(sequence, viewport)->bytes[center], 3 * Pixels(sequence, viewport)->bytes[center + 1]);
    reference();
    auto uncovered = Packet({DestroyRenderEntity{{scene, {4, 1}}}});
    uncovered->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
    Submit(std::move(uncovered));
    Complete(sequence, 60s);
    render();
    ASSERT_TRUE(Pixels(sequence, viewport));
    EXPECT_EQ(greenImage, Pixels(sequence, viewport)->bytes);
    reference();
    for (uint32_t scenario = 0; scenario < 4; ++scenario) {
        const bool meshRevision = scenario >= 2;
        if (meshRevision) {
            const auto readyKey = Key(1201, scenario);
            (void)PublishMeshResource(readyKey, HostMeshGeometry({.6f, 1.f, 1.f}));
            events.clear();
            Submit(Packet());
            Complete(sequence, 60s);
            ASSERT_TRUE(Until(
                [&] {
                    return std::ranges::any_of(events, [&](const auto &event) {
                        const auto *ready = std::get_if<ResourceStateChanged>(&event);
                        return ready && ready->resource == readyKey && ready->state == ResidencyState::RESIDENT;
                    });
                },
                60s));
            bounce.mesh = {readyKey, 1};
        }
        std::vector<RenderCommand> rejectedCommands;
        if (meshRevision)
            rejectedCommands.emplace_back(SetRenderMesh{{scene, {1, 1}}, bounce.MeshDesc(), revision++});
        bounce.world.v[12] = scenario % 2 ? -.75f : .75f;
        rejectedCommands.emplace_back(SetRenderTransform{{scene, {1, 1}}, bounce.world, revision++});
        auto rejected = Packet(std::move(rejectedCommands));
        rejected->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
        events.clear();
        const auto waitFailure = [&] {
            ASSERT_TRUE(Until([&] { return Find<RendererFailure>() != nullptr; }, 60s));
            EXPECT_EQ(renderer->GetState(), RendererState::RUNNING);
        };
        if (scenario % 2 && info.backend == API::VULKAN) {
            SubmitFault injection(*static_cast<VulkanDevice *>(Instance::Get()->GetDevice()));
            Submit(std::move(rejected));
            waitFailure();
            EXPECT_TRUE(injection.triggered);
        } else {
            EncodeFault injection(*Instance::Get()->GetDevice());
            Submit(std::move(rejected));
            waitFailure();
            EXPECT_TRUE(injection.triggered);
        }
        events.clear();
        render();
        ASSERT_TRUE(Pixels(sequence, viewport));
        const auto retried = Pixels(sequence, viewport)->bytes;
        reference();
        settings.gi.enabled = false;
        render();
        settings.gi.enabled = true;
        render();
        ASSERT_TRUE(Pixels(sequence, viewport));
        EXPECT_EQ(retried, Pixels(sequence, viewport)->bytes) << "scenario=" << scenario;
    }
    std::array<std::vector<uint8_t>, 2> queuedReference;
    const auto                          enqueueBounce = [&](uint32_t position) {
        bounce.world.v[12] = position ? -.75f : .75f;
        auto frame         = Packet({SetRenderTransform{{scene, {1, 1}}, bounce.world, revision++}});
        frame->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
        frame->readbacks.push_back(viewport);
        const auto frameSequence = sequence;
        Submit(std::move(frame));
        return frameSequence;
    };
    for (uint32_t position = 0; position < 2; ++position) {
        settings.gi.enabled = false;
        render();
        settings.gi.enabled = true;
        Complete(enqueueBounce(position), 60s);
        ASSERT_TRUE(Pixels(sequence, viewport));
        queuedReference[position] = Pixels(sequence, viewport)->bytes;
    }
    events.clear();
    std::vector<uint64_t> queued;
    for (uint32_t frame = 0; frame < 6; ++frame)
        queued.push_back(enqueueBounce(frame % 2));
    Complete(queued.back(), 60s);
    for (size_t i = 0; i < queued.size(); ++i) {
        Complete(queued[i], 60s);
        ASSERT_TRUE(Pixels(queued[i], viewport));
        EXPECT_EQ(queuedReference[i % 2], Pixels(queued[i], viewport)->bytes);
    }
}

TEST_P(RendererRuntimeFeatureTest, SceneGeometrySameVersionCpuRetryAfterBudgetRelease)
{
    Stop();
    events.clear();
    info.maxPendingResourceBytes = 4 * 1024 * 1024;
    Create();
    struct GeometryProbe final : IFrameGraphFeature {
        std::atomic<uint32_t> successes{0};
        Name                  GetName() const override
        {
            return Name("test.scene.geometry.retry");
        }
        FrameOperationResult BuildFrame(FrameGraphBuildContext &context, const FrameExtensionPayload &) override
        {
            const auto &inputs = context.GetInputs();
            if (!inputs.sceneGeometry || inputs.prepared->views.empty())
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Expected frozen scene geometry"};
            const auto result = inputs.sceneGeometry->Resolve(inputs.prepared->views.front().sceneGeometry);
            if (const auto *error = std::get_if<RendererError>(&result)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, error->message};
            }
            const auto &instances = std::get<std::vector<ResolvedSceneGeometry>>(result);
            if (instances.empty())
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Expected a retained mesh"};
            ++successes;
            return FrameOperationComplete{};
        }
    };
    auto probe = std::make_shared<GeometryProbe>();
    auto host  = renderer->GetResourceHost();
    ASSERT_TRUE(host);
    auto fillerProxy                      = host->CreateMeshWithMetadata(Mesh(), Key(1209).product, 1, 1);
    auto meshProxy                        = host->CreateMeshWithMetadata(Mesh(), Key(1201).product, 1, 1);
    ownedResources.meshHandles[Key(1209)] = fillerProxy.GetHandle();
    ownedResources.meshHandles[Key(1201)] = meshProxy.GetHandle();
    (void)PublishMaterialResource(Key(1202), Material());
    auto initial = Scene();
    initial->featureCommands.emplace_back(RegisterRenderFeature{{62, 1}, probe->GetName(), probe});
    TestEntity entity;
    entity.mesh     = {Key(1209), 1};
    entity.material = {Key(1202), 1};
    initial->commands.emplace_back(entity.Create({scene, {1, 1}}));
    Submit(std::move(initial));
    Complete(sequence, 60s);
    const auto render = [&](std::unique_ptr<FramePacket> frame, bool inspect = true) {
        frame->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, {}));
        if (inspect) {
            FrameExtensionPayload payload;
            payload.feature              = probe->GetName();
            payload.outputs              = {viewport};
            payload.requireSceneGeometry = true;
            frame->extensions.push_back(std::move(payload));
        }
        Submit(std::move(frame));
        Complete(sequence, 60s);
    };
    EXPECT_EQ(meshProxy.GetCpuGeometry(), nullptr);
    ASSERT_FALSE(std::holds_alternative<FrameError>(meshProxy.SubscribeCpuGeometry()));
    entity.mesh = {Key(1201), 1};
    render(Packet({entity.Create({scene, {0, 1}})}));
    EXPECT_EQ(probe->successes.load(), 1u);
    EXPECT_NE(meshProxy.GetCpuGeometry(), nullptr);
    fillerProxy = {};
    render(Packet({DestroyRenderEntity{{scene, {1, 1}}}}), false);
    render(Packet());
    EXPECT_EQ(probe->successes.load(), 2u);
    ASSERT_FALSE(std::holds_alternative<FrameError>(meshProxy.UnsubscribeCpuGeometry()));
    render(Packet(), false);
    EXPECT_EQ(meshProxy.GetCpuGeometry(), nullptr);
    meshProxy = {};
}

TEST_P(RendererRuntimeFeatureTest, VctLargeOriginIncrementalMatchesFullRebuild)
{
    constexpr uint32_t  size = 64;
    ShaderCompilerSlang compiler;
    auto               *previous = ShaderCompilerFactory::Get().GetCompiler();
    ShaderCompilerFactory::Get().Register(&compiler);
    struct RestoreCompiler {
        IShaderCompiler *previous;
        ~RestoreCompiler()
        {
            ShaderCompilerFactory::Get().Register(previous);
        }
    } restore{previous};
    const auto compiled = CompileShaderTechnique(*TestShaderSources(), renderer->GetInfo().backend,
                                                 {.vertex   = {.relativePath = "aurora/materials/Lit.slang", .entry = "VSMain"},
                                                  .fragment = {.relativePath = "aurora/materials/Lit.slang", .entry = "FSMain"}});
    ASSERT_TRUE(std::holds_alternative<RenderTechniqueData>(compiled));
    auto program  = std::get<RenderTechniqueData>(compiled);
    program.depth = {.test = true, .write = true};
    auto packet   = Scene();
    for (auto &command : packet->commands)
        if (auto *output = std::get_if<CreateViewport>(&command))
            output->desc.extent = {size, size};
    (void)PublishMeshResource(Key(1201), Mesh());
    (void)PublishMaterialResource(Key(1301), TestSceneMaterial(program, Vector4{1, 1, 1, 1}));
    (void)PublishMaterialResource(Key(1302), TestSceneMaterial(program, Vector4{1, .02f, .02f, 1}));
    Submit(std::move(packet));
    Complete(sequence, 60s);
    uint64_t          revision       = 1;
    uint32_t          nextGeneration = 1;
    SceneViewSettings settings;
    settings.gi.enabled = 1;
    settings.gi.method  = SceneGiMethod::VCT;
    settings.gi.debug   = SceneGiDebug::INDIRECT_ONLY;
    settings.gi.spacing = .05f;
    settings.gi.countX = settings.gi.countY = settings.gi.countZ = 2;
    settings.gi.normalBias                                       = .008f;
    settings.gi.maxDistance                                      = 1;
    const auto render                                            = [&](std::vector<RenderCommand> commands = {}) {
        auto frame = Packet(std::move(commands));
        frame->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
        frame->readbacks.push_back(viewport);
        Submit(std::move(frame));
        Complete(sequence, 60s);
    };
    uint32_t   comparison = 0;
    const auto compare    = [&] {
        ASSERT_TRUE(Pixels(sequence, viewport));
        const auto incremental         = Pixels(sequence, viewport)->bytes;
        settings.gi.vctForceFullUpdate = 1;
        render();
        ASSERT_TRUE(Pixels(sequence, viewport));
        const auto &full = Pixels(sequence, viewport)->bytes;
        ASSERT_EQ(incremental.size(), full.size());
        uint32_t maximum = 0;
        for (size_t i = 0; i < full.size(); ++i)
            maximum = std::max(maximum, uint32_t(std::abs(int(incremental[i]) - int(full[i]))));
        RecordProperty("large_origin_comparison_" + std::to_string(comparison++) + "_max_error", int(maximum));
        EXPECT_EQ(maximum, 0u);
        settings.gi.vctForceFullUpdate = 0;
    };
    for (const float origin : {-100000.f, 100000.f}) {
        for (const uint32_t resolution : {32u, 64u}) {
            SCOPED_TRACE(origin);
            SCOPED_TRACE(resolution);
            settings.gi.origin        = {-.025f, -.025f, origin};
            settings.gi.vctResolution = resolution;
            ViewDesc camera;
            camera.scene           = scene;
            camera.output          = viewport;
            camera.projection.v[0] = camera.projection.v[5] = 40;
            camera.view.v[14]                               = -origin - .0390625f;
            camera.cameraPosition                           = {0, 0, origin - .1f};
            TestEntity receiver;
            receiver.mesh       = {Key(1201), 1};
            receiver.material   = {Key(1301), 1};
            receiver.world.v[0] = receiver.world.v[5] = .025f;
            receiver.world.v[14]                      = origin + .046875f;
            auto bounce                               = receiver;
            bounce.material                           = {Key(1302), 1};
            bounce.world.v[0] = bounce.world.v[5] = -.025f;
            bounce.world.v[10]                    = -1;
            bounce.world.v[14]                    = origin + .0234375f;
            RenderLightDesc light{{1, 1, 1}, 4, 0, RenderLightKind::DIRECTIONAL, {-1, 0, -.25f}};
            const uint32_t  generation = nextGeneration++;
            render({UpdateView{view, camera, revision++}, receiver.Create({scene, {0, generation}}), bounce.Create({scene, {1, generation}}),
                    CreateRenderEntity{{scene, {2, generation}}, RenderIdentityMatrix(), {}, std::nullopt, nullptr, light}});
            render();
            ASSERT_TRUE(Pixels(sequence, viewport));
            const size_t center = ((size / 2) * size + size / 2) * 4;
            RecordProperty("large_origin_case_" + std::to_string(generation) + "_red", int(Pixels(sequence, viewport)->bytes[center]));
            EXPECT_GT(Pixels(sequence, viewport)->bytes[center], 8);
            compare();
            bounce.world.v[14] += .0078125f;
            render({SetRenderTransform{{scene, {1, generation}}, bounce.world, revision++}});
            compare();
            render({DestroyRenderEntity{{scene, {1, generation}}}});
            compare();
            Pixel(sequence, viewport, size / 2, size / 2, {0, 0, 0});
            render({DestroyRenderEntity{{scene, {0, generation}}}, DestroyRenderEntity{{scene, {2, generation}}}});
        }
    }
}

TEST_P(RendererRuntimeFeatureTest, ProbeHistoryRejectedFrameMatchesSkippedSubmission)
{
    CheckGiRejectedHistory(SceneGiMethod::PROBES);
}

TEST_P(RendererRuntimeFeatureTest, VctProbeCacheRejectedFrameAndRefreshRecovery)
{
    CheckGiRejectedHistory(SceneGiMethod::VCT_PROBES);
}

TEST_P(RendererRuntimeFeatureTest, ProbeRejectedSettingsRollbackPreservesAcceptedHistory)
{
    for (const auto change : {GiHistoryChange::DISABLE, GiHistoryChange::LAYOUT})
        CheckGiRejectedHistory(SceneGiMethod::PROBES, change);
}

TEST_P(RendererRuntimeFeatureTest, VctProbeCacheRejectedSettingsRollbackPreservesAcceptedHistory)
{
    for (const auto change : {GiHistoryChange::DISABLE, GiHistoryChange::LAYOUT, GiHistoryChange::RESOLUTION})
        CheckGiRejectedHistory(SceneGiMethod::VCT_PROBES, change);
}

TEST_P(RendererRuntimeFeatureTest, VctRejectedSettingsRollbackPreservesAcceptedHistory)
{
    for (const auto change : {GiHistoryChange::DISABLE, GiHistoryChange::LAYOUT, GiHistoryChange::RESOLUTION})
        CheckGiRejectedHistory(SceneGiMethod::VCT, change);
}

TEST_P(RendererRuntimeFeatureTest, ExplicitComputeAndFullscreenRunWithoutSceneMaterialOrBatch)
{
    auto       packet  = Packet({CreateViewport{viewport, {ViewportKind::OFFSCREEN, {8, 8}}}});
    const auto feature = ExplicitPasses(info.backend, false);
    ASSERT_TRUE(feature);
    packet->featureCommands.push_back(RegisterRenderFeature{{0, 1}, feature->GetName(), feature});
    packet->extensions.push_back({feature->GetName(), {}, {viewport}});
    packet->readbacks.push_back(viewport);
    Submit(std::move(packet));
    Complete(sequence);
    Pixel(sequence, viewport, 4, 4, {0, 0, 255});
}

TEST_P(RendererRuntimeFeatureTest, SceneQueueUsesTheMatchingTagInsteadOfTheFirstTechnique)
{
    auto packet = Scene();
    (void)PublishMeshResource(Key(1201), Mesh());
    auto mat    = Material();
    auto shadow = mat.techniques.front();
    shadow.tag  = Name("shadow");
    const Vector4 blue{0, 0, 1, 1};
    shadow.parameters.values.front().value = MakeShaderData(blue);
    mat.techniques.insert(mat.techniques.begin(), std::move(shadow));
    (void)PublishMaterialResource(Key(1202), std::move(mat));
    TestEntity entity;
    entity.mesh     = {Key(1201), 1};
    entity.material = {Key(1202), 1};
    packet->commands.push_back(entity.Create({scene, {0, 1}}));
    Submit(std::move(packet));
    Complete(sequence);
    Pixel(sequence, viewport, 4, 4, {255, 0, 0});
}

TEST_P(RendererRuntimeFeatureTest, SceneQueueOmitsMaterialsWithoutItsTag)
{
    auto packet = Scene();
    (void)PublishMeshResource(Key(1201), Mesh());
    auto mat                   = Material();
    mat.techniques.front().tag = Name("shadow");
    (void)PublishMaterialResource(Key(1202), std::move(mat));
    TestEntity entity;
    entity.mesh     = {Key(1201), 1};
    entity.material = {Key(1202), 1};
    packet->commands.push_back(entity.Create({scene, {0, 1}}));
    Submit(std::move(packet));
    Complete(sequence);
    Pixel(sequence, viewport, 4, 4, {0, 0, 0});
}

TEST_P(RendererRuntimeFeatureTest, MissingImageInAnotherTechniqueDoesNotSuppressTheOpaqueQueue)
{
    auto packet = Scene();
    (void)PublishMeshResource(Key(1201), Mesh());
    auto                    mat = Material();
    RenderMaterialTechnique shadow;
    shadow.tag     = Name("shadow");
    shadow.program = CompileHostRaster(renderer->GetInfo(), R"(
        #include <aurora/materials/DrawPushConstants.slangh>
        #include <aurora/pipeline/OpaquePass.slangh>
        [AuroraResource(2,0,"fixture/Shadow")] [[vk::binding(0,2)]] Texture2D<float4> opacity : register(t0, space2);
        [AuroraResource(2,1,"fixture/Shadow")] [[vk::binding(1,2)]] SamplerState sampling : register(s1, space2);
        float4 VSMain(float3 position : POSITION) : SV_Position {
            return mul(gOpaquePass.viewProjection, mul(LoadSceneObjectWorld(gDrawPush.objectIndex), float4(position, 1)));
        }
        float4 FSMain() : SV_Target { return opacity.Sample(sampling, float2(.5, .5)); }
    )");
    ASSERT_TRUE(shadow.program.vertex && shadow.program.fragment);
    shadow.parameters.set = 2;
    shadow.parameters.images.push_back({Name("opacity"), Key(1269)});
    shadow.parameters.samplers.push_back({Name("sampling"), {}});
    mat.techniques.push_back(std::move(shadow));
    (void)PublishMaterialResource(Key(1202), std::move(mat));
    TestEntity entity;
    entity.mesh     = {Key(1201), 1};
    entity.material = {Key(1202), 1};
    packet->commands.push_back(entity.Create({scene, {0, 1}}));
    Submit(std::move(packet));
    Complete(sequence);
    Pixel(sequence, viewport, 4, 4, {255, 0, 0});
}

TEST_P(RendererRuntimeFeatureTest, B13DisableAndRetireFeatureReleaseInstanceAfterFrames)
{
    const ViewportId                  ui{1, 1};
    auto                              feature  = Ui();
    std::weak_ptr<IFrameGraphFeature> lifetime = feature;
    auto                              packet   = Scene();
    AddMesh(*packet);
    ViewportDesc target;
    target.extent = {8, 8};
    packet->commands.push_back(CreateViewport{ui, target});
    ViewDesc uiScene;
    uiScene.scene    = scene;
    uiScene.output   = ui;
    uiScene.drawTags = 0;
    packet->commands.push_back(CreateView{{1, 1}, uiScene});
    packet->featureCommands.push_back(RegisterRenderFeature{{0, 1}, Name("ui"), std::move(feature)});
    packet->extensions.push_back(UiSnapshot(ui, {viewport, 0}));
    packet->readbacks = {ui};
    Submit(std::move(packet));
    Complete(sequence);
    Pixel(sequence, ui, 4, 4, {255, 0, 0});
    EXPECT_FALSE(lifetime.expired());
    auto disable = Packet();
    disable->featureCommands.push_back(SetRenderFeatureEnabled{{0, 1}, false});
    disable->extensions.push_back(UiSnapshot(ui, {viewport, 0}));
    disable->readbacks = {ui};
    Submit(std::move(disable));
    Complete(sequence);
    Pixel(sequence, ui, 4, 4, {0, 0, 0});
    auto retire = Packet();
    retire->featureCommands.push_back(RetireRenderFeature{{0, 1}});
    Submit(std::move(retire));
    Complete(sequence);
    EXPECT_TRUE(Until([&] { return Find<RenderFeatureRetired>(); }));
    EXPECT_TRUE(lifetime.expired());
    auto replace = Packet();
    replace->featureCommands.push_back(RegisterRenderFeature{{0, 2}, Name("ui"), Ui()});
    replace->extensions.push_back(UiSnapshot(ui, {viewport, 0}));
    replace->readbacks = {ui};
    Submit(std::move(replace));
    Complete(sequence);
    Pixel(sequence, ui, 4, 4, {255, 0, 0});
}

TEST_P(RendererRuntimeFeatureTest, B13QueuedCompositionFramesKeepTheirOwnRevisionAndSize)
{
    const ViewportId ui{1, 1};
    auto             initial = Scene();
    AddMesh(*initial);
    ViewportDesc desc;
    desc.extent = {8, 8};
    initial->commands.push_back(CreateViewport{ui, desc});
    initial->featureCommands.push_back(RegisterRenderFeature{{0, 1}, Name("ui"), Ui()});
    initial->extensions.push_back(UiSnapshot(ui, {viewport, 0}));
    initial->readbacks = {ui};
    Submit(std::move(initial));
    Complete(sequence);
    ASSERT_TRUE(Until([&] {
        return std::count_if(events.begin(), events.end(), [](const auto &event) {
                   const auto *state = std::get_if<ResourceStateChanged>(&event);
                   return state && state->state == ResidencyState::RESIDENT;
               }) == 2;
    }));
    for (uint64_t revision = 1; revision <= 6; ++revision) {
        auto packet = Packet({ResizeViewport{viewport, {static_cast<uint32_t>(8 + revision), 8}, revision},
                              ResizeViewport{ui, {static_cast<uint32_t>(16 + revision), 8}, revision}});
        packet->extensions.push_back(UiSnapshot(ui, {viewport, revision}));
        packet->readbacks = {ui};
        Submit(std::move(packet));
    }
    renderer->RequestShutdown();
    ASSERT_TRUE(Until([&] { return Find<RendererStopped>(); }));
    for (uint64_t seq = 1; seq <= sequence; ++seq) {
        const auto *pixels = Pixels(seq, ui);
        ASSERT_TRUE(pixels) << seq;
        EXPECT_EQ(pixels->extent.width, seq == 1 ? 8u : static_cast<uint32_t>(15 + seq));
        Pixel(seq, ui, pixels->extent.width / 2, 4, {255, 0, 0});
    }
    EXPECT_FALSE(Find<RendererFailure>());
}

TEST_P(RendererRuntimeFeatureTest, B13StaleGenerationNeverSamplesAReplacementOutput)
{
    const ViewportId ui{1, 1};
    auto             initial = Scene();
    AddMesh(*initial);
    ViewportDesc desc;
    desc.extent = {8, 8};
    initial->commands.push_back(CreateViewport{ui, desc});
    initial->featureCommands.push_back(RegisterRenderFeature{{0, 1}, Name("ui"), Ui()});
    initial->extensions.push_back(UiSnapshot(ui, {viewport, 0}));
    initial->readbacks = {ui};
    Submit(std::move(initial));
    Complete(sequence);
    Submit(Packet({DestroyViewport{viewport}}));
    ASSERT_TRUE(Until([&] { return Find<ViewportDestroyed>(); }));
    const ViewportId replacement{0, 2};
    ViewDesc         camera;
    camera.scene  = scene;
    camera.output = replacement;
    auto next     = Packet({CreateViewport{replacement, desc}, UpdateView{view, camera, 1}});
    next->extensions.push_back(UiSnapshot(ui, {viewport, 0}));
    next->readbacks = {ui};
    Submit(std::move(next));
    Complete(sequence);
    Pixel(sequence, ui, 4, 4, {0, 0, 0});
    auto fresh = Packet();
    fresh->extensions.push_back(UiSnapshot(ui, {replacement, 0}));
    fresh->readbacks = {ui};
    Submit(std::move(fresh));
    Complete(sequence);
    Pixel(sequence, ui, 4, 4, {255, 0, 0});
}

TEST_P(RendererRuntimeFeatureTest, B13UnavailableNativeUiDoesNotRemoveTheSharedOffscreenProducer)
{
    WNDCLASSW cls{};
    cls.lpfnWndProc   = DefWindowProcW;
    cls.hInstance     = GetModuleHandleW(nullptr);
    cls.lpszClassName = L"AuroraB13Ui";
    RegisterClassW(&cls);
    const auto window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, cls.lpszClassName, L"Aurora B13", WS_POPUP, 0, 0, 64, 48, nullptr,
                                        nullptr, cls.hInstance, nullptr);
    ASSERT_TRUE(window);
    ShowWindow(window, SW_SHOWNOACTIVATE);
    const ViewportId native{1, 1}, ui{2, 1};
    auto             initial = Scene();
    AddMesh(*initial);
    ViewportDesc desc;
    desc.kind         = ViewportKind::NATIVE_WINDOW;
    desc.extent       = {64, 48};
    desc.format       = PixelFormat::BGRA8_UNORM;
    desc.nativeWindow = reinterpret_cast<uintptr_t>(window);
    initial->commands.push_back(CreateViewport{native, desc});
    desc        = {};
    desc.extent = {16, 8};
    initial->commands.push_back(CreateViewport{ui, desc});
    initial->featureCommands.push_back(RegisterRenderFeature{{0, 1}, Name("ui"), Ui()});
    initial->extensions = {UiSnapshot(native, {viewport, 0}), UiSnapshot(ui, {viewport, 0})};
    initial->readbacks  = {ui};
    Submit(std::move(initial));
    Complete(sequence);
    Pixel(sequence, ui, 8, 4, {255, 0, 0});
    ShowWindow(window, SW_MINIMIZE);
    auto next        = Packet();
    next->extensions = {UiSnapshot(native, {viewport, 0}), UiSnapshot(ui, {viewport, 0})};
    next->readbacks  = {ui};
    Submit(std::move(next));
    Complete(sequence);
    Pixel(sequence, ui, 8, 4, {255, 0, 0});
    auto close = Packet({DestroyViewport{native}});
    close->featureCommands.push_back(RetireRenderFeature{{0, 1}});
    Submit(std::move(close));
    const bool retired = Until([&] { return Find<ViewportDestroyed>() && Find<RenderFeatureRetired>(); });
    EXPECT_TRUE(retired);
    Stop();
    DestroyWindow(window);
}

TEST_P(RendererRuntimeFeatureTest, LateResourcesBecomeResidentWithoutAnotherHostPacket)
{
    (void)PublishMeshResource(Key(1201), Mesh());
    Submit(Packet());
    Complete(sequence);
    EXPECT_TRUE(Until([&] {
        return std::any_of(events.begin(), events.end(), [](const auto &event) {
            const auto *resource = std::get_if<ResourceStateChanged>(&event);
            return resource && resource->state == ResidencyState::RESIDENT;
        });
    }));
}

TEST_P(RendererRuntimeFeatureTest, MovingMeshKeepsMaterialWhileViewportIsSuspended)
{
    auto first = Scene();
    auto host  = renderer->GetResourceHost();
    ASSERT_TRUE(host);
    auto meshProxy                        = host->CreateMeshWithMetadata(Mesh(), Key(1201).product, 1, 1);
    ownedResources.meshHandles[Key(1201)] = meshProxy.GetHandle();
    (void)PublishMaterialResource(Key(1202), Material());
    TestEntity initialEntity;
    initialEntity.mesh     = {Key(1201), 1};
    initialEntity.material = {Key(1202), 1};
    first->commands.push_back(initialEntity.Create({scene, {0, 1}}));
    Submit(std::move(first));
    Complete(sequence);
    Pixel(sequence, viewport, 4, 4, {255, 0, 0});

    for (uint64_t revision = 2; revision != 5; ++revision) {
        ASSERT_FALSE(std::holds_alternative<FrameError>(host->HotReloadMesh(meshProxy, Mesh(), revision)));
        ownedResources.meshHandles[Key(1201, revision)] = meshProxy.GetHandle();
        TestEntity entity;
        entity.mesh        = {Key(1201, revision), revision};
        entity.material    = {Key(1202), revision};
        entity.world.v[12] = .1f;
        auto hidden        = Packet({ResizeViewport{viewport, {}, revision * 2}, SetRenderMesh{{scene, {0, 1}}, entity.MeshDesc(), revision * 2},
                                     SetRenderTransform{{scene, {0, 1}}, entity.world, revision * 2 + 1}});
        Submit(std::move(hidden));
        Complete(sequence);

        auto restored       = Packet({ResizeViewport{viewport, {12, 10}, revision * 2 + 1}});
        restored->readbacks = {viewport};
        Submit(std::move(restored));
        Complete(sequence);
        Pixel(sequence, viewport, 6, 5, {255, 0, 0});
    }
    meshProxy = {};
}

TEST_P(RendererRuntimeFeatureTest, ChunkBudgetDefersFrozenDrawUntilItsExactResourcesAreResident)
{
    Stop();
    events.clear();
    info.maxUploadBytesPerFrame = 16;
    Create();
    auto packet = Scene();
    (void)PublishMeshResource(Key(1201), Mesh());
    (void)PublishMaterialResource(Key(1202), Material());
    TestEntity entity;
    entity.mesh     = {Key(1201), 1};
    entity.material = {Key(1202), 1};
    packet->commands.emplace_back(entity.Create({scene, {0, 1}}));
    Submit(std::move(packet));
    Complete(sequence);
    ASSERT_TRUE(Until([&] {
        return std::count_if(events.begin(), events.end(), [](const auto &event) {
                   const auto *resource = std::get_if<ResourceStateChanged>(&event);
                   return resource && resource->state == ResidencyState::RESIDENT;
               }) == 2;
    }));
    events.clear();
    auto next = Packet();
    next->readbacks.push_back(viewport);
    Submit(std::move(next));
    Complete(sequence);
    ASSERT_TRUE(Find<ViewportReadback>());
    EXPECT_EQ(Find<ViewportReadback>()->bytes[(4 * 8 + 4) * 4], 255);
}

TEST_P(RendererRuntimeFeatureTest, SharedUploadSurvivesOneSubscriberAndCancelsAfterTheLast)
{
    Stop();
    events.clear();
    info.maxUploadBytesPerFrame = 16;
    Create();
    auto host = renderer->GetResourceHost();
    ASSERT_TRUE(host);
    auto primary                          = host->CreateMeshWithMetadata(Mesh(), Key(1201).product, 1, 1);
    ownedResources.meshHandles[Key(1201)] = primary.GetHandle();
    auto       copy                       = primary;
    auto       packet                     = Scene();
    TestEntity entity;
    entity.mesh = {Key(1201), 1};
    packet->commands.push_back(entity.Create({scene, {0, 1}}));
    packet->commands.push_back(entity.Create({scene, {1, 1}}));
    Submit(std::move(packet));
    Complete(sequence);
    ASSERT_TRUE(Until([&] {
        return std::any_of(events.begin(), events.end(), [](const auto &event) {
            const auto *resource = std::get_if<ResourceStateChanged>(&event);
            return resource && resource->state == ResidencyState::RESIDENT;
        });
    }));
    events.clear();
    copy = {};
    Submit(Packet({DestroyRenderEntity{{scene, {0, 1}}}}));
    Complete(sequence);
    EXPECT_EQ(host->GetHostRefCount(primary.GetHandle()), 1u);
    events.clear();
    const auto releasedHandle = primary.GetHandle();
    primary                   = {};
    EXPECT_EQ(host->GetHostRefCount(releasedHandle), 0u);
    Submit(Packet({DestroyRenderEntity{{scene, {1, 1}}}}));
    Complete(sequence);
}

TEST_P(RendererRuntimeFeatureTest, HotUpdateUsesTheFrozenOldMaterialUntilTheNewVersionIsResident)
{
    auto host = renderer->GetResourceHost();
    ASSERT_TRUE(host);
    auto packet = Scene();
    (void)PublishMeshResource(Key(1201), Mesh());
    auto       matProxy = PublishMaterialResource(Key(1202), Material());
    TestEntity entity;
    entity.mesh     = {Key(1201), 1};
    entity.material = {Key(1202), 1};
    packet->commands.push_back(entity.Create({scene, {0, 1}}));
    Submit(std::move(packet));
    Complete(sequence);
    events.clear();
    auto        updated                                        = Material();
    const float green[]                                        = {0, 1, 0, 1};
    updated.techniques.front().parameters.values.front().value = MakeShaderData(Vector4{green[0], green[1], green[2], green[3]});
    ownedResources.materialHandles[Key(1202, 2)]               = matProxy.GetDefaultInstance().GetHandle();
    entity.material                                            = {Key(1202, 2), 2};
    auto update                                                = Packet({SetRenderMesh{{scene, {0, 1}}, entity.MeshDesc(), 1}});
    update->readbacks.push_back(viewport);
    Submit(std::move(update));
    Complete(sequence);
    ASSERT_TRUE(Find<ViewportReadback>());
    EXPECT_EQ(Find<ViewportReadback>()->bytes[(4 * 8 + 4) * 4], 255);
    ASSERT_FALSE(
        std::holds_alternative<FrameError>(host->HotReloadMaterial(matProxy, std::make_shared<const RenderMaterialData>(std::move(updated)), 2)));
    Submit(Packet());
    Complete(sequence);
    ASSERT_TRUE(Until([&] {
        return std::any_of(events.begin(), events.end(), [](const auto &event) {
            const auto *resource = std::get_if<ResourceStateChanged>(&event);
            return resource && resource->resource.revision == 2 && resource->state == ResidencyState::RESIDENT;
        });
    }));
    events.clear();
    auto next = Packet();
    next->readbacks.push_back(viewport);
    Submit(std::move(next));
    Complete(sequence);
    ASSERT_TRUE(Find<ViewportReadback>());
    EXPECT_EQ(Find<ViewportReadback>()->bytes[(4 * 8 + 4) * 4], 0);
    EXPECT_EQ(Find<ViewportReadback>()->bytes[(4 * 8 + 4) * 4 + 1], 255);
}

TEST_P(RendererRuntimeFeatureTest, DefaultDescriptorCapacityRejectsOversizedFrame)
{
    if (GetParam() == 2)
        GTEST_SKIP() << "DX12 uses a shared resource descriptor heap rather than Vulkan descriptor set limits";
    Stop();
    events.clear();
    Create();
    auto packet = Scene();
    AddDistinctMaterialBatches(*packet, 300);
    Submit(std::move(packet));
    ASSERT_TRUE(Until([&] { return Find<RendererFailure>(); }));
    EXPECT_EQ(Find<RendererFailure>()->error.code, RendererErrorCode::OUT_OF_MEMORY);
}

TEST_P(RendererRuntimeFeatureTest, ConfiguredDescriptorCapacityRendersLargeFramesAcrossLeaseReuse)
{
    Stop();
    events.clear();
    info.resourceDescriptors = 4096;
    info.samplerDescriptors  = 256;
    info.descriptorSets      = 384;
    Create();
    auto packet = Scene();
    AddDistinctMaterialBatches(*packet, 300);
    Submit(std::move(packet));
    Complete(sequence);
    for (uint32_t i = 0; i < 4; ++i) {
        auto next = Packet();
        next->readbacks.push_back(viewport);
        Submit(std::move(next));
        Complete(sequence);
        Pixel(sequence, viewport, 4, 4, {255, 0, 0});
    }
}

TEST_P(RendererRuntimeFeatureTest, PhysicalSurfaceBrdfBoundsWhiteFurnaceEnergy)
{
    struct CompilerScope {
        ShaderCompilerSlang compiler;
        IShaderCompiler    *previous = ShaderCompilerFactory::Get().GetCompiler();
        CompilerScope()
        {
            ShaderCompilerFactory::Get().Register(&compiler);
        }
        ~CompilerScope()
        {
            ShaderCompilerFactory::Get().Register(previous);
        }
    } compiler;
    const std::string source  = R"(
#include <aurora/pipeline/OpaquePass.slangh>
#include <aurora/materials/DrawPushConstants.slangh>
#include <aurora/materials/SurfaceLighting.slang>
float4 VSMain(float3 position : POSITION) : SV_Position {
    return mul(gOpaquePass.viewProjection, mul(LoadSceneObjectWorld(gDrawPush.objectIndex), float4(position,1)));
}
float4 FSMain(float4 position : SV_Position) : SV_Target {
    float metallic = position.x < 4.0 ? 0.0 : 1.0;
    float roughness = position.y < 4.0 ? 0.35 : 1.0;
    float NoV = ((uint)position.x & 1u) == 0u ? 1.0 : 0.1;
    float3 eye = float3(sqrt(1.0 - NoV * NoV), 0, NoV);
    float3 energy = 0;
    for (uint y = 0; y < 64; ++y) {
        float NoL = (float(y) + 0.5) / 64.0;
        float radius = sqrt(1.0 - NoL * NoL);
        for (uint x = 0; x < 64; ++x) {
            float phi = (float(x) + 0.5) * (2.0 * SURFACE_PI / 64.0);
            float3 light = float3(radius * cos(phi), radius * sin(phi), NoL);
            energy += SurfaceDirectBrdf(float3(0,0,1), eye, light, float3(1), roughness, metallic) * NoL;
        }
    }
    return float4(energy * (SURFACE_PI / 4096.0), 1);
})";
    auto              program = CompileHostRaster(renderer->GetInfo(), source);
    ASSERT_TRUE(program.vertex && program.fragment);
    RenderMaterialData matData;
    auto              &technique = matData.techniques.emplace_back();
    technique.tag                = Name("opaque");
    technique.program            = std::move(program);
    (void)PublishMeshResource(Key(1201), Mesh());
    (void)PublishMaterialResource(Key(1202), std::move(matData));
    auto       packet = Scene();
    TestEntity entity;
    entity.mesh        = {Key(1201), 1};
    entity.material    = {Key(1202), 1};
    entity.world.v[14] = .5f;
    packet->commands.emplace_back(entity.Create({scene, {0, 1}}));
    Submit(std::move(packet));
    Complete(sequence, 60s);
    const auto *pixels = Pixels(sequence, viewport);
    ASSERT_TRUE(pixels);
    for (const uint32_t y : {2u, 5u}) {
        for (const uint32_t x : {2u, 3u, 4u, 5u}) {
            const auto value = pixels->bytes[(y * 8 + x) * 4];
            EXPECT_LE(value, 130) << "furnace x=" << x << " y=" << y;
            EXPECT_GT(value, x < 4 ? 45 : 25) << "furnace x=" << x << " y=" << y;
        }
    }
}

TEST_P(RendererRuntimeFeatureTest, ProductionLitUsesPhysicalUnitsInverseSquareMetalnessAndRoughness)
{
    struct CompilerScope {
        ShaderCompilerSlang compiler;
        IShaderCompiler    *previous = ShaderCompilerFactory::Get().GetCompiler();
        CompilerScope()
        {
            ShaderCompilerFactory::Get().Register(&compiler);
        }
        ~CompilerScope()
        {
            ShaderCompilerFactory::Get().Register(previous);
        }
    } compiler;
    const std::string source  = R"(
#define VSMain ProductionVSMain
#define FSMain ProductionFSMain
#include <aurora/materials/Lit.slang>
#undef VSMain
#undef FSMain
SceneVarying VSMain(float3 position : POSITION) { return ProductionVSMain(position); }
float4 FSMain(SceneVarying input) : SV_Target {
    return ShadeLitSurface(float3(0), float3(0,0,-1), gMaterial.tint, gMaterial.surface.x, gMaterial.surface.y);
})";
    auto              program = CompileHostRaster(renderer->GetInfo(), source);
    ASSERT_TRUE(program.vertex && program.fragment);
    auto material                                          = TestSceneMaterial(std::move(program), {.18f, .18f, .18f, 1});
    material.techniques.front().parameters.values[1].value = MakeShaderData(Vector4{1, 0, 0, 0});
    auto matKey                                            = Key(1202);
    auto matProxy                                          = PublishMaterialResource(matKey, material);
    (void)PublishMeshResource(Key(1201), Mesh());
    auto initial                                                   = Scene();
    std::get<CreateView>(initial->commands[2]).desc.cameraPosition = {0, 0, -1};
    TestEntity entity;
    entity.mesh        = {Key(1201), 1};
    entity.material    = {matKey, 1};
    entity.world.v[14] = .5f;
    RenderLightDesc light;
    light.kind         = RenderLightKind::POINT;
    light.unit         = RenderLightUnit::PHOTOMETRIC;
    light.range        = 1000;
    light.intensity    = 80000;
    Matrix4 lightWorld = RenderIdentityMatrix();
    lightWorld.v[14]   = -1;
    initial->commands.emplace_back(entity.Create({scene, {0, 1}}));
    initial->commands.emplace_back(CreateRenderEntity{{scene, {1, 1}}, lightWorld, {}, std::nullopt, nullptr, light});
    initial->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, {0, 0, 0}));
    Submit(std::move(initial));
    Complete(sequence, 60s);
    const auto sample = [&]() {
        auto packet     = Packet();
        matKey.revision = packet->sequence;
        auto host       = renderer->GetResourceHost();
        EXPECT_TRUE(host);
        if (host) {
            const auto hr = host->HotReloadMaterial(matProxy, std::make_shared<const RenderMaterialData>(material), packet->sequence);
            EXPECT_FALSE(std::holds_alternative<FrameError>(hr));
        }
        ownedResources.materialHandles[matKey] = matProxy.GetDefaultInstance().GetHandle();
        entity.material                        = {matKey, packet->sequence};
        packet->commands.emplace_back(SetRenderMesh{{scene, {0, 1}}, entity.MeshDesc(), packet->sequence});
        packet->commands.emplace_back(SetRenderTransform{{scene, {1, 1}}, lightWorld, packet->sequence * 2});
        packet->commands.emplace_back(SetRenderLight{{scene, {1, 1}}, light, packet->sequence * 2 + 1});
        packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, {0, 0, 0}));
        packet->readbacks.push_back(viewport);
        Submit(std::move(packet));
        Complete(sequence);
        const auto *pixels = Pixels(sequence, viewport);
        EXPECT_NE(pixels, nullptr);
        std::array<uint8_t, 3> rgb{};
        if (pixels)
            std::copy_n(pixels->bytes.data() + (4 * 8 + 4) * 4, 3, rgb.data());
        return rgb;
    };
    const auto nearLight = sample();
    EXPECT_NEAR(nearLight[0], 114, 2);
    lightWorld.v[14]    = -2;
    const auto farLight = sample();
    EXPECT_NEAR(static_cast<float>(nearLight[0]) / std::max<uint8_t>(farLight[0], 1), 4.f, .2f);
    light.kind      = RenderLightKind::DIRECTIONAL;
    light.direction = {0, 0, 1};
    EXPECT_NEAR(sample()[0], nearLight[0], 2);
    light.kind           = RenderLightKind::POINT;
    light.unit           = RenderLightUnit::LEGACY_RELATIVE;
    light.intensity      = 1;
    const auto legacyFar = sample();
    lightWorld.v[14]     = -1;
    EXPECT_NEAR(sample()[0], legacyFar[0], 1);
    light.kind                                             = RenderLightKind::DIRECTIONAL;
    light.unit                                             = RenderLightUnit::PHOTOMETRIC;
    light.intensity                                        = 100;
    material.techniques.front().parameters.values[0].value = MakeShaderData(Vector4{.8f, .1f, .02f, 1});
    material.techniques.front().parameters.values[1].value = MakeShaderData(Vector4{.25f, 1, 0, 0});
    const auto metal                                       = sample();
    EXPECT_GT(metal[0], 35);
    EXPECT_LT(metal[1], 8);
    EXPECT_LT(metal[2], 3);
    material.techniques.front().parameters.values[1].value = MakeShaderData(Vector4{1, 1, 0, 0});
    EXPECT_LT(sample()[0], 2);
    light.intensity  = 0;
    const auto unlit = sample();
    EXPECT_EQ(unlit, (std::array<uint8_t, 3>{0, 0, 0}));
}

TEST_P(RendererRuntimeFeatureTest, AuthoredSpecularWithoutWeatherGeneratesBoundedDfgAndHonorsOverride)
{
    struct CompilerScope {
        ShaderCompilerSlang compiler;
        IShaderCompiler    *previous = ShaderCompilerFactory::Get().GetCompiler();
        CompilerScope()
        {
            ShaderCompilerFactory::Get().Register(&compiler);
        }
        ~CompilerScope()
        {
            ShaderCompilerFactory::Get().Register(previous);
        }
    } compiler;
    const std::string source  = R"(
#define VSMain ProductionVSMain
#define FSMain ProductionFSMain
#include <aurora/materials/Lit.slang>
#undef VSMain
#undef FSMain
SceneVarying VSMain(float3 position : POSITION) { return ProductionVSMain(position); }
float4 FSMain(SceneVarying input) : SV_Target {
    float4 lit = ShadeLitSurface(float3(0), float3(0,0,-1), gMaterial.tint, gMaterial.surface.x, gMaterial.surface.y);
    return float4(lit.rgb * 0.5, 1);
})";
    auto              program = CompileHostRaster(renderer->GetInfo(), source);
    ASSERT_TRUE(program.vertex && program.fragment);
    auto material                                          = TestSceneMaterial(std::move(program), {1, 1, 1, 1});
    material.techniques.front().parameters.values[1].value = MakeShaderData(Vector4{1, 1, 0, 0});
    auto matKey                                            = Key(1202);
    auto matProxy                                          = PublishMaterialResource(matKey, material);
    (void)PublishMeshResource(Key(1201), Mesh());
    auto initial                                    = Scene();
    auto camera                                     = std::get<CreateView>(initial->commands[2]).desc;
    camera.cameraPosition                           = {0, 0, -1};
    std::get<CreateView>(initial->commands[2]).desc = camera;
    TestEntity entity;
    entity.mesh        = {Key(1201), 1};
    entity.material    = {matKey, 1};
    entity.world.v[14] = .5f;
    RenderLightDesc light;
    light.kind               = RenderLightKind::DIRECTIONAL;
    light.unit               = RenderLightUnit::PHOTOMETRIC;
    light.direction          = {0, 0, 1};
    light.intensity          = 1000;
    const auto publishEnv1x1 = [&](RenderResourceKey key, std::array<uint16_t, 4> color) {
        DecodedTextureData data;
        data.desc.format      = PixelFormat::RGBA16_SFLOAT;
        data.desc.extent      = {1u, 1u, 1u};
        data.desc.mipLevels   = 1u;
        data.desc.arrayLayers = 1u;
        data.desc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
        DecodedImageMip mip;
        mip.mipLevel   = 0u;
        mip.arrayLayer = 0u;
        mip.extent     = {1u, 1u, 1u};
        mip.rowPitch   = sizeof(color);
        mip.bytes.resize(sizeof(color));
        std::memcpy(mip.bytes.data(), color.data(), sizeof(color));
        data.mips.push_back(std::move(mip));
        (void)PublishTextureResource(key, std::move(data));
    };
    SceneEnvironmentInputs inputs;
    inputs[1] = Key(1401);
    initial->commands.emplace_back(entity.Create({scene, {0, 1}}));
    initial->commands.emplace_back(CreateRenderEntity{{scene, {1, 1}}, RenderIdentityMatrix(), {}, std::nullopt, nullptr, light});
    publishEnv1x1(Key(1401), {0x3c00, 0x3c00, 0x3c00, 0x3c00});
    publishEnv1x1(Key(1402), {0x3800, 0, 0, 0x3c00});
    initial->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, {0, 0, 1}, inputs));
    Submit(std::move(initial));
    Complete(sequence, 60s);
    const auto sample = [&]() {
        auto packet     = Packet();
        matKey.revision = packet->sequence;
        auto host       = renderer->GetResourceHost();
        EXPECT_TRUE(host);
        if (host) {
            const auto hr = host->HotReloadMaterial(matProxy, std::make_shared<const RenderMaterialData>(material), packet->sequence);
            EXPECT_FALSE(std::holds_alternative<FrameError>(hr));
        }
        ownedResources.materialHandles[matKey] = matProxy.GetDefaultInstance().GetHandle();
        entity.material                        = {matKey, packet->sequence};
        packet->commands.emplace_back(SetRenderMesh{{scene, {0, 1}}, entity.MeshDesc(), packet->sequence});
        packet->commands.emplace_back(SetRenderLight{{scene, {1, 1}}, light, packet->sequence});
        packet->commands.emplace_back(UpdateView{view, camera, packet->sequence});
        packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, {0, 0, 1}, inputs));
        packet->readbacks.push_back(viewport);
        Submit(std::move(packet));
        Complete(sequence);
        const auto *pixels = Pixels(sequence, viewport);
        EXPECT_NE(pixels, nullptr);
        return pixels ? pixels->bytes[(4 * 8 + 4) * 4] : uint8_t{0};
    };
    // A rough white conductor reflects about 0.307 of a uniform environment at normal incidence.
    EXPECT_NEAR(sample(), 40, 3);
    light.intensity                                        = 0;
    camera.cameraPosition                                  = {std::sqrt(1.f - .0078125f * .0078125f), 0, -.0078125f};
    material.techniques.front().parameters.values[1].value = MakeShaderData(Vector4{.5546875f, 1, 0, 0});
    const auto grazing                                     = sample();
    EXPECT_LE(grazing, 129);
    EXPECT_GE(grazing, 120);
    inputs[2] = Key(1402);
    EXPECT_NEAR(sample(), 64, 1);
}

TEST_P(RendererRuntimeFeatureTest, EnvironmentInputsUseNeutralDefaultsExactVersionsAndPrefilteredMip)
{
    struct CompilerScope {
        ShaderCompilerSlang compiler;
        IShaderCompiler    *previous = ShaderCompilerFactory::Get().GetCompiler();
        CompilerScope()
        {
            ShaderCompilerFactory::Get().Register(&compiler);
        }
        ~CompilerScope()
        {
            ShaderCompilerFactory::Get().Register(previous);
        }
    } compiler;
    ShaderFileSystem files;
    ASSERT_TRUE(LoadTestShaderSources(files));
    ShaderRef reference;
    reference.relativePath = "aurora/materials/Lit.slang";
    const auto compiled    = CompileShaderTechnique(files, info.backend, {{reference.relativePath, "VSMain"}, {reference.relativePath, "FSMain"}});
    ASSERT_TRUE(std::holds_alternative<RenderTechniqueData>(compiled));
    (void)PublishMeshResource(Key(1201), Mesh());
    (void)PublishMaterialResource(Key(1202), TestSceneMaterial(std::get<RenderTechniqueData>(compiled), {1, 1, 1, 1}));
    auto initial                                                   = Scene();
    std::get<CreateView>(initial->commands[2]).desc.cameraPosition = {0, 0, -1};
    TestEntity entity;
    entity.world.v[14] = .5f;
    entity.mesh        = {Key(1201), 1};
    entity.material    = {Key(1202), 1};
    initial->commands.emplace_back(entity.Create({scene, {0, 1}}));
    Submit(std::move(initial));
    Complete(sequence, 60s);
    const auto makeEnvTexture = [](RenderImageLayout layout, std::array<uint16_t, 4> color,
                                   std::optional<std::pair<uint32_t, std::array<uint16_t, 4>>> overrideMip = std::nullopt) {
        DecodedTextureData data;
        data.desc.format      = layout.format;
        data.desc.extent      = {layout.width, layout.height, 1u};
        data.desc.mipLevels   = layout.mipLevels;
        data.desc.arrayLayers = layout.arrayLayers;
        data.desc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
        for (uint32_t level = 0; level < layout.mipLevels; ++level) {
            const uint32_t  w = std::max(1u, layout.width >> level);
            const uint32_t  h = std::max(1u, layout.height >> level);
            DecodedImageMip mip;
            mip.mipLevel   = level;
            mip.arrayLayer = 0u;
            mip.extent     = {w, h, 1u};
            mip.rowPitch   = w * static_cast<uint32_t>(sizeof(color));
            mip.bytes.resize(size_t(w) * h * sizeof(color));
            const auto fill = (overrideMip && overrideMip->first == level) ? overrideMip->second : color;
            for (size_t offset = 0; offset < mip.bytes.size(); offset += sizeof(fill))
                std::memcpy(mip.bytes.data() + offset, fill.data(), sizeof(fill));
            data.mips.push_back(std::move(mip));
        }
        return data;
    };
    const auto queue = [&](SceneEnvironmentInputs inputs, std::vector<RenderCommand> commands = {}, float intensity = 1.f) {
        auto packet = Packet(std::move(commands));
        packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, {1, 0, intensity}, inputs));
        packet->readbacks.push_back(viewport);
        const auto submitted = packet->sequence;
        Submit(std::move(packet));
        return submitted;
    };
    const auto expect = [&](uint64_t submitted, std::array<uint8_t, 3> expected) {
        ASSERT_TRUE(Until([&] { return Pixels(submitted, viewport) != nullptr; }));
        const auto *pixel = Pixels(submitted, viewport)->bytes.data() + (4 * 8 + 4) * 4;
        for (size_t i = 0; i < expected.size(); ++i)
            EXPECT_NEAR(pixel[i], expected[i], 2);
    };
    SceneEnvironmentInputs inputs{Key(1301), {}, {}};
    const auto             pending = queue(inputs);
    Complete(pending);
    expect(pending, {44, 44, 44});
    const RenderImageLayout imageLayout{2, 1, 2, 1, PixelFormat::RGBA16_SFLOAT};
    // Half-float constants: 4, 1 and 0.5 preserve radiance above the UNORM range.
    (void)PublishTextureResource(Key(1301), makeEnvTexture(imageLayout, {0x4400, 0, 0, 0x3c00}));
    const auto red = queue(inputs);
    inputs[0]      = Key(1301, 2);
    (void)PublishTextureResource(Key(1301, 2), makeEnvTexture(imageLayout, {0, 0x3c00, 0, 0x3c00}));
    const auto green = queue(inputs);
    Complete(green);
    expect(red, {228, 0, 0});
    expect(green, {0, 182, 0});
    const std::array<uint16_t, 4> blue{0, 0, 0x4e40, 0x3c00}; // 25 in mip 1; base and final mip remain black.
    (void)PublishTextureResource(Key(1302), makeEnvTexture(imageLayout, {0, 0, 0, 0x3c00}));
    (void)PublishTextureResource(Key(1303), makeEnvTexture({4, 2, 3, 1, PixelFormat::RGBA16_SFLOAT}, {0, 0, 0, 0x3c00}, std::pair{1u, blue}));
    (void)PublishTextureResource(Key(1304), makeEnvTexture(imageLayout, {0x3800, 0, 0, 0x3c00}));
    inputs          = {Key(1302), Key(1303), Key(1304)};
    const auto spec = queue(inputs);
    Complete(spec);
    expect(spec, {0, 0, 156});
    const auto disabled = queue(inputs, {}, 0);
    Complete(disabled);
    expect(disabled, {0, 0, 0});
    Stop();
}

TEST_P(RendererRuntimeFeatureTest, DynamicSkyProbesKeepViewsAndQueuedRevisionsIndependentAndHonorAuthoredOverride)
{
    struct CompilerScope {
        ShaderCompilerSlang compiler;
        IShaderCompiler    *previous = ShaderCompilerFactory::Get().GetCompiler();
        CompilerScope()
        {
            ShaderCompilerFactory::Get().Register(&compiler);
        }
        ~CompilerScope()
        {
            ShaderCompilerFactory::Get().Register(previous);
        }
    } compiler;
    class MediumInput final : public IRenderStageContributor, public ISceneMediumProvider {
    public:
        const void *QueryExtensionInterface(SceneExtensionTypeId interfaceId) const noexcept override
        {
            return interfaceId == SCENE_MEDIUM_PROVIDER_INTERFACE ? static_cast<const ISceneMediumProvider *>(this) : nullptr;
        }
        Name GetName() const override
        {
            return Name("test.sky-medium");
        }
        RenderStageMask GetStageMask() const override
        {
            return StageBit(RenderStage::SKY_AND_MEDIUM);
        }
        bool RequiresDepth() const override
        {
            return false;
        }
        std::optional<RendererError> Validate(const FrameExtensionPayload &payload) const override
        {
            if (payload.outputs.size() != 1 || payload.bytes.size() != sizeof(SceneHeightFog))
                return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Invalid test medium payload"};
            SceneHeightFog medium;
            std::memcpy(&medium, payload.bytes.data(), sizeof(medium));
            return ValidateSceneHeightFog(medium);
        }
        std::variant<RendererError, std::optional<SceneHeightFog>> DescribeMedium(const FrameExtensionPayload &payload) const override
        {
            if (const auto error = Validate(payload))
                return *error;
            SceneHeightFog medium;
            std::memcpy(&medium, payload.bytes.data(), sizeof(medium));
            return std::optional<SceneHeightFog>{medium};
        }
        FrameOperationResult OnBuildStage(RenderStage, FrameGraphBuildContext &, const SceneStageViewContext &, const FrameExtensionPayload &) override
        {
            return FrameOperationComplete{};
        }
    };
    const ViewportId second{1, 1};
    ShaderFileSystem files;
    ASSERT_TRUE(LoadTestShaderSources(files));
    const auto compiled =
        CompileShaderTechnique(files, info.backend, {{"aurora/materials/Lit.slang", "VSMain"}, {"aurora/materials/Lit.slang", "FSMain"}});
    ASSERT_TRUE(std::holds_alternative<RenderTechniqueData>(compiled));
    (void)PublishMeshResource(Key(1201), Mesh());
    (void)PublishMaterialResource(Key(1202), TestSceneMaterial(std::get<RenderTechniqueData>(compiled), {1, 1, 1, 1}));
    auto  initial          = Scene();
    auto &camera           = std::get<CreateView>(initial->commands[2]).desc;
    camera.cameraPosition  = {0, 100, -1};
    camera.view.v[13]      = -100;
    camera.view.v[14]      = 1;
    ViewDesc other         = camera;
    other.output           = second;
    other.cameraPosition.y = 5000;
    other.view.v[13]       = -5000;
    initial->commands.emplace_back(CreateViewport{second, {ViewportKind::OFFSCREEN, {8, 8}}});
    initial->commands.emplace_back(CreateView{{1, 1}, other});
    for (uint32_t i = 0; i < 2; ++i) {
        TestEntity entity;
        entity.world.v[13] = i ? 5000.f : 100.f;
        entity.world.v[14] = -.5f;
        entity.mesh        = {Key(1201), 1};
        entity.material    = {Key(1202), 1};
        initial->commands.emplace_back(entity.Create({scene, {i, 1}}));
    }
    initial->featureCommands.emplace_back(RegisterSceneExtension{{10, 1}, {63, 1}, std::make_shared<MediumInput>()});
    Submit(std::move(initial));
    Complete(sequence);
    const auto sky = [](ViewportId output, Vector3 beam) {
        SceneHeightFog medium;
        medium.volume.steps       = 16;
        medium.volume.lightSteps  = 4;
        medium.volume.rayleigh    = {0.00001f, 0.00001f, 0.00001f};
        medium.volume.sunRadiance = beam;
        medium.volume.ambient     = 0;
        FrameExtensionPayload payload;
        payload.feature = Name("test.sky-medium");
        payload.outputs = {output};
        payload.bytes.resize(sizeof(medium));
        std::memcpy(payload.bytes.data(), &medium, sizeof(medium));
        return payload;
    };
    const auto queue = [&](bool swapped, const SceneEnvironmentInputs &authored, std::vector<RenderCommand> commands = {}) {
        auto packet = Packet(std::move(commands));
        packet->extensions.push_back(sky(viewport, swapped ? Vector3{0, 0, 8} : Vector3{8, 0, 0}));
        packet->extensions.push_back(sky(second, swapped ? Vector3{8, 0, 0} : Vector3{0, 0, 8}));
        packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, {1, 3, authored[0] ? 1.f : 0.f}, authored));
        packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), second, {1, 3, 0}));
        packet->readbacks    = {viewport, second};
        const auto submitted = packet->sequence;
        Submit(std::move(packet));
        return submitted;
    };
    const auto redBlue = queue(false, {});
    Complete(redBlue, 60s);
    const auto blueRed      = queue(true, {});
    const auto redBlueAgain = queue(false, {});
    Complete(redBlueAgain);
    const auto expectChannel = [&](uint64_t submitted, ViewportId output, uint32_t channel) {
        ASSERT_TRUE(Until([&] { return Pixels(submitted, output) != nullptr; }));
        const auto *pixel = Pixels(submitted, output)->bytes.data() + (4 * 8 + 4) * 4;
        EXPECT_GT(pixel[channel], 30);
        EXPECT_LT(pixel[(channel + 1) % 3], 2);
        EXPECT_LT(pixel[(channel + 2) % 3], 2);
    };
    expectChannel(redBlue, viewport, 0);
    expectChannel(redBlue, second, 2);
    expectChannel(blueRed, viewport, 2);
    expectChannel(blueRed, second, 0);
    expectChannel(redBlueAgain, viewport, 0);
    expectChannel(redBlueAgain, second, 2);
    DecodedTextureData greenTex;
    greenTex.desc.format      = PixelFormat::RGBA16_SFLOAT;
    greenTex.desc.extent      = {1u, 1u, 1u};
    greenTex.desc.mipLevels   = 1u;
    greenTex.desc.arrayLayers = 1u;
    greenTex.desc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
    const std::array<uint16_t, 4> texel{0, 0x3c00, 0, 0x3c00};
    DecodedImageMip               greenMip;
    greenMip.mipLevel   = 0u;
    greenMip.arrayLayer = 0u;
    greenMip.extent     = {1u, 1u, 1u};
    greenMip.rowPitch   = sizeof(texel);
    greenMip.bytes.resize(sizeof(texel));
    std::memcpy(greenMip.bytes.data(), texel.data(), sizeof(texel));
    greenTex.mips.push_back(std::move(greenMip));
    (void)PublishTextureResource(Key(1350), std::move(greenTex));
    const auto overrideSky = queue(false, {Key(1350), {}, {}});
    Complete(overrideSky);
    expectChannel(overrideSky, viewport, 1);
    expectChannel(overrideSky, second, 2);
    Stop();
}

TEST_P(RendererRuntimeFeatureTest, UiRepeatedBindingsShareDescriptorsAcrossDifferentClips)
{
    editor::UiSnapshotProducer producer(renderer->GetResourceHost());
    auto                       packet = Packet({CreateViewport{viewport, {ViewportKind::OFFSCREEN, {32, 32}}}});
    packet->featureCommands.push_back(RegisterRenderFeature{{0, 1}, Name("ui"), Ui()});
    ui::UIPaintContext paint;
    paint.Begin({0, 0, 32, 32});
    for (uint32_t i = 0; i < 300; ++i) {
        paint.PushClip({0, 0, i % 2 ? 31.f : 32.f, 32});
        paint.AddRoundedRect({0, 0, 32, 32}, 0xFF00FF00, 2);
        paint.PopClip();
    }
    ASSERT_GT(paint.GetDrawData().commands.size(), 128u);
    auto encoded = producer.Snapshot(Name("ui"), viewport, {32, 32}, paint.GetDrawData(), {});
    ASSERT_TRUE(std::holds_alternative<FrameExtensionPayload>(encoded));
    packet->extensions.push_back(std::get<FrameExtensionPayload>(std::move(encoded)));
    packet->readbacks.push_back(viewport);
    producer.Flush(*packet);
    Submit(std::move(packet));
    Complete(sequence);
    const auto *pixels = Pixels(sequence, viewport);
    ASSERT_TRUE(pixels);
    EXPECT_GT(pixels->bytes[(16 * 32 + 16) * 4 + 1], 240);
}

TEST_P(RendererRuntimeFeatureTest, TransformedRoundedUiUsesLayoutCoordinatesAndSurfaceClip)
{
    editor::UiSnapshotProducer producer(renderer->GetResourceHost());
    auto                       packet = Packet({CreateViewport{viewport, {ViewportKind::OFFSCREEN, {64, 64}}}});
    packet->featureCommands.push_back(RegisterRenderFeature{{0, 1}, Name("ui"), Ui()});
    ui::UIPaintContext paint;
    paint.Begin({0, 0, 64, 64});
    paint.AddRect({0, 0, 64, 64}, 0xFF0000FF);
    paint.PushTransform({2, 0, 8, 0, 1.5f, 10});
    paint.PushClip({4, 4, 12, 20});
    paint.AddRoundedRect({4, 4, 20, 20}, 0xFF00FF00, 4);
    paint.PopClip();
    paint.PopTransform();
    auto encoded = producer.Snapshot(Name("ui"), viewport, {64, 64}, paint.GetDrawData(), {});
    ASSERT_TRUE(std::holds_alternative<FrameExtensionPayload>(encoded));
    packet->extensions.push_back(std::get<FrameExtensionPayload>(std::move(encoded)));
    packet->readbacks.push_back(viewport);
    producer.Flush(*packet);
    Submit(std::move(packet));
    Complete(sequence);
    const auto *pixels = Pixels(sequence, viewport);
    ASSERT_TRUE(pixels);
    EXPECT_GT(pixels->bytes[(28 * 64 + 24) * 4 + 1], 240);
    EXPECT_LT(pixels->bytes[(28 * 64 + 24) * 4], 10);
    EXPECT_GT(pixels->bytes[(16 * 64 + 16) * 4], 240);
    EXPECT_GT(pixels->bytes[(28 * 64 + 40) * 4], 240);
    EXPECT_GT(pixels->bytes[(28 * 64 + 8) * 4], 240);
}

TEST_P(RendererRuntimeFeatureTest, SharedPassLayoutsKeepViewsAndQueuedFrameDataIndependent)
{
    auto             first = Scene();
    const ViewportId second{1, 1}, colorOutput{2, 1};
    ViewDesc         camera;
    camera.scene           = scene;
    camera.output          = second;
    camera.projection.v[0] = 0.25f;
    first->commands.push_back(CreateViewport{second, {ViewportKind::OFFSCREEN, {8, 8}}});
    first->commands.push_back(CreateViewport{colorOutput, {ViewportKind::OFFSCREEN, {8, 8}}});
    first->commands.push_back(CreateView{{1, 1}, camera});
    TestEntity entity;
    entity.mesh     = {Key(1201), 1};
    entity.material = {Key(1202), 1};
    first->commands.push_back(entity.Create({scene, {0, 1}}));
    (void)PublishMeshResource(Key(1201), Mesh());
    (void)PublishMaterialResource(Key(1202), HostMaterialData(renderer->GetInfo(), true, true, false));
    first->featureCommands.push_back(RegisterRenderFeature{{2, 1}, Name("header.color"), HeaderColor(renderer->GetInfo())});
    first->extensions.push_back(HeaderColorPayload(colorOutput, {0, 1, 0, 1}));
    first->readbacks = {viewport, second, colorOutput};
    Submit(std::move(first));
    Complete(sequence);
    ASSERT_TRUE(Until([&] {
        return std::count_if(events.begin(), events.end(), [&](const auto &event) {
                   const auto *resource = std::get_if<ResourceStateChanged>(&event);
                   return resource && resource->state == ResidencyState::RESIDENT &&
                          (resource->resource == Key(1201) || resource->resource == Key(1202));
               }) == 2;
    }));
    auto baseline = Packet();
    baseline->extensions.push_back(HeaderColorPayload(colorOutput, {0, 1, 0, 1}));
    baseline->readbacks = {viewport, second, colorOutput};
    const auto initial  = baseline->sequence;
    Submit(std::move(baseline));
    entity.world.v[0] = 0.25f;
    auto next         = Packet({SetRenderTransform{{scene, {0, 1}}, entity.world, 1}});
    next->extensions.push_back(HeaderColorPayload(colorOutput, {0, 0, 1, 1}));
    next->readbacks = {viewport, second, colorOutput};
    Submit(std::move(next));
    Complete(sequence);
    ASSERT_TRUE(Until([&] { return Pixels(initial, viewport) && Pixels(sequence, colorOutput); }));
    Pixel(initial, viewport, 1, 4, {255, 0, 0});
    Pixel(initial, second, 1, 4, {0, 0, 0});
    Pixel(initial, second, 4, 4, {255, 0, 0});
    Pixel(initial, colorOutput, 1, 4, {0, 255, 0});
    Pixel(sequence, viewport, 1, 4, {0, 0, 0});
    Pixel(sequence, viewport, 4, 4, {255, 0, 0});
    Pixel(sequence, colorOutput, 1, 4, {0, 0, 255});
}

TEST_P(RendererRuntimeFeatureTest, SharedBatchShaderCanOmitViewAndUseStaticBatchBinding)
{
    auto  packet           = Scene();
    auto &camera           = std::get<CreateView>(packet->commands[2]).desc;
    camera.projection.v[0] = 0.25f;
    TestEntity entity;
    entity.mesh     = {Key(1201), 1};
    entity.material = {Key(1202), 1};
    packet->commands.push_back(entity.Create({scene, {0, 1}}));
    (void)PublishMeshResource(Key(1201), Mesh());
    auto material = HostMaterialData(renderer->GetInfo(), false, false, false);
    ASSERT_EQ(material.techniques.front().program.reflection.resources.size(), 2u);
    EXPECT_EQ(material.techniques.front().program.reflection.resources.front().set, 3u);
    EXPECT_EQ(material.techniques.front().program.reflection.resources.front().type, ShaderResourceType::STORAGE_BUFFER);
    (void)PublishMaterialResource(Key(1202), std::move(material));
    Submit(std::move(packet));
    Complete(sequence);
    Pixel(sequence, viewport, 1, 4, {255, 0, 0});
}

TEST_P(RendererRuntimeFeatureTest, SharedTextureBindingsKeepProducerOutputsAndQueuedFramesIndependent)
{
    const ViewportId producer{0, 1}, firstOutput{1, 1}, secondOutput{2, 1};
    auto first = Packet({CreateViewport{producer, {ViewportKind::OFFSCREEN, {8, 8}}}, CreateViewport{firstOutput, {ViewportKind::OFFSCREEN, {8, 8}}},
                         CreateViewport{secondOutput, {ViewportKind::OFFSCREEN, {8, 8}}}});
    first->featureCommands.push_back(RegisterRenderFeature{{0, 1}, Name("header.color"), HeaderColor(renderer->GetInfo())});
    first->featureCommands.push_back(RegisterRenderFeature{{1, 1}, Name("sampled.color"), SampledColor(renderer->GetInfo())});
    first->extensions  = {HeaderColorPayload(producer, {1, 1, 1, 1}),
                          TextureToScreenInput(Name("sampled.color"), firstOutput, ViewOutputRef{producer, 0}, {1, 0, 0, 1}),
                          TextureToScreenInput(Name("sampled.color"), secondOutput, ViewOutputRef{producer, 0}, {0, 1, 0, 1})};
    first->readbacks   = {producer, firstOutput, secondOutput};
    const auto initial = first->sequence;
    Submit(std::move(first));
    auto next        = Packet();
    next->extensions = {HeaderColorPayload(producer, {0, 1, 1, 1}),
                        TextureToScreenInput(Name("sampled.color"), firstOutput, ViewOutputRef{producer, 0}, {0, 0, 1, 1}),
                        TextureToScreenInput(Name("sampled.color"), secondOutput, ViewOutputRef{producer, 0}, {1, 0, 0, 1})};
    next->readbacks  = {producer, firstOutput, secondOutput};
    Submit(std::move(next));
    Complete(sequence);
    Pixel(initial, producer, 4, 4, {255, 255, 255});
    Pixel(initial, firstOutput, 4, 4, {255, 0, 0});
    Pixel(initial, secondOutput, 4, 4, {0, 255, 0});
    Pixel(sequence, producer, 4, 4, {0, 255, 255});
    Pixel(sequence, firstOutput, 4, 4, {0, 0, 255});
    Pixel(sequence, secondOutput, 4, 4, {0, 0, 0});
}

TEST_P(RendererRuntimeFeatureTest, SharedTextureBindingsRejectStaleOutputThenRecoverAfterDiscard)
{
    const ViewportId sampled{1, 1};
    auto first = Packet({CreateViewport{viewport, {ViewportKind::OFFSCREEN, {8, 8}}}, CreateViewport{sampled, {ViewportKind::OFFSCREEN, {8, 8}}}});
    first->featureCommands.push_back(RegisterRenderFeature{{0, 1}, Name("header.color"), HeaderColor(renderer->GetInfo())});
    first->featureCommands.push_back(RegisterRenderFeature{{1, 1}, Name("sampled.color"), SampledColor(renderer->GetInfo())});
    first->extensions = {HeaderColorPayload(viewport, {1, 0, 0, 1}),
                         TextureToScreenInput(Name("sampled.color"), sampled, ViewOutputRef{viewport, 1})};
    first->readbacks  = {sampled};
    Submit(std::move(first));
    ASSERT_TRUE(Until([&] { return Find<RendererFailure>(); }));
    EXPECT_EQ(renderer->GetState(), RendererState::RUNNING);
    EXPECT_FALSE(Find<ViewportReadback>());
    events.clear();
    auto recover        = Packet({ResizeViewport{viewport, {16, 8}, 1}});
    recover->extensions = {HeaderColorPayload(viewport, {0, 1, 0, 1}),
                           TextureToScreenInput(Name("sampled.color"), sampled, ViewOutputRef{viewport, 1})};
    recover->readbacks  = {sampled};
    Submit(std::move(recover));
    Complete(sequence);
    Pixel(sequence, sampled, 4, 4, {0, 255, 0});
}

TEST_P(RendererRuntimeFeatureTest, SharedTextureBindingsPinExactAssetVersionsAcrossUploadAndRelease)
{
    const ViewportId other{1, 1};
    const auto       oldKey = Key(1401), newKey = Key(1401, 2);
    const auto       makeTex = [](std::vector<uint8_t> rgba) {
        DecodedTextureData data;
        data.desc.format      = PixelFormat::RGBA8_UNORM;
        data.desc.extent      = {1u, 1u, 1u};
        data.desc.mipLevels   = 1u;
        data.desc.arrayLayers = 1u;
        data.desc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
        data.mips.push_back({.mipLevel = 0u, .arrayLayer = 0u, .extent = {1u, 1u, 1u}, .rowPitch = 4u, .bytes = std::move(rgba)});
        return data;
    };
    auto host = renderer->GetResourceHost();
    ASSERT_TRUE(host);
    auto oldProxy = host->CreateTextureWithMetadata(makeTex({255, 0, 0, 255}), oldKey.product, oldKey.revision, oldKey.usageVariant);
    auto first    = Packet({CreateViewport{viewport, {ViewportKind::OFFSCREEN, {8, 8}}}, CreateViewport{other, {ViewportKind::OFFSCREEN, {8, 8}}}});
    first->featureCommands.push_back(RegisterRenderFeature{{0, 1}, Name("sampled.color"), SampledColor(renderer->GetInfo())});
    first->extensions  = {TextureToScreenInput(Name("sampled.color"), viewport, oldKey)};
    first->readbacks   = {viewport};
    const auto initial = first->sequence;
    Submit(std::move(first));
    Complete(initial);
    ASSERT_TRUE(Until([&] {
        return std::any_of(events.begin(), events.end(), [&](const auto &event) {
            const auto *resource = std::get_if<ResourceStateChanged>(&event);
            return resource && resource->resource == oldKey && resource->state == ResidencyState::RESIDENT;
        });
    }));
    auto newProxy    = host->CreateTextureWithMetadata(makeTex({0, 0, 255, 255}), newKey.product, newKey.revision, newKey.usageVariant);
    auto next        = Packet();
    next->extensions = {TextureToScreenInput(Name("sampled.color"), viewport, oldKey), TextureToScreenInput(Name("sampled.color"), other, newKey)};
    next->readbacks  = {viewport, other};
    Submit(std::move(next));
    // Release oldProxy while frame 2 is in flight; deferred retirement must keep its GPU image alive through completion.
    oldProxy = {};
    Complete(sequence);
    Pixel(initial, viewport, 4, 4, {255, 0, 0});
    Pixel(sequence, viewport, 4, 4, {255, 0, 0});
    Pixel(sequence, other, 4, 4, {0, 0, 255});
    Submit(Packet());
    Complete(sequence);
    newProxy = {};
}

TEST_P(RendererRuntimeFeatureTest, TsaaViewReassignmentSurvivesOldSceneRetirementInTheSamePacket)
{
    ShaderCompilerSlang compiler;
    auto               *previousCompiler = ShaderCompilerFactory::Get().GetCompiler();
    ShaderCompilerFactory::Get().Register(&compiler);
    ScopeExit         restoreCompiler{[&] { ShaderCompilerFactory::Get().Register(previousCompiler); }};
    ScopeExit         stopRenderer{[&] { Stop(); }};
    constexpr SceneId replacement{1, 1};
    SceneViewSettings settings;
    settings.hdr             = 1;
    settings.tsaa.mode       = SceneTsaaMode::TSAA;
    settings.tsaa.statistics = true;
    const auto sample        = [&](std::unique_ptr<FramePacket> packet, uint64_t expectedPhase, bool hasHistory) {
        packet->extensions = {SceneViewInput(Name("aurora.scene"), viewport, settings)};
        packet->readbacks.clear();
        Submit(std::move(packet));
        Complete(sequence, 60s);
        ASSERT_FALSE(Find<RendererFailure>());
        const FrameImageStatistics *statistics = nullptr;
        for (const auto &event : events)
            if (const auto *completed = std::get_if<FrameCompleted>(&event); completed && completed->sequence == sequence)
                for (const auto &entry : completed->imageStatistics)
                    if (entry.feature == Name("scene.tsaa") && entry.view == view)
                        statistics = &entry;
        ASSERT_TRUE(statistics);
        const auto phase = std::ranges::find_if(statistics->values, [](const auto &value) { return value.name == Name("phase"); });
        ASSERT_NE(phase, statistics->values.end());
        EXPECT_EQ(phase->value, expectedPhase);
        if (hasHistory)
            EXPECT_GT(statistics->channelSums[1], 0u);
        else
            EXPECT_EQ(statistics->channelSums[1], 0u);
    };
    auto initial = Scene();
    initial->commands.emplace_back(CreateScene{replacement, {}});
    ASSERT_NO_FATAL_FAILURE(sample(std::move(initial), 0, false));
    ASSERT_NO_FATAL_FAILURE(sample(Packet(), 1, true));
    ViewDesc camera;
    camera.scene  = replacement;
    camera.output = viewport;
    // The new candidate is built before the old Scene's same-packet retirement callback.
    ASSERT_NO_FATAL_FAILURE(sample(Packet({UpdateView{view, camera, 1}, DestroyScene{scene}}), 0, false));
    ASSERT_TRUE(Until([&] {
        const auto *retired = Find<SceneDestroyed>();
        return retired && retired->scene == scene;
    }));
    ASSERT_NO_FATAL_FAILURE(sample(Packet(), 1, true));
    ASSERT_NO_FATAL_FAILURE(sample(Packet(), 2, true));
}

TEST_P(RendererRuntimeFeatureTest, TsaaHdrConstantAndNonfiniteReferenceCases)
{
    struct CompilerScope {
        ShaderCompilerSlang compiler;
        IShaderCompiler    *previous = ShaderCompilerFactory::Get().GetCompiler();
        CompilerScope()
        {
            ShaderCompilerFactory::Get().Register(&compiler);
        }
        ~CompilerScope()
        {
            ShaderCompilerFactory::Get().Register(previous);
        }
    } compiler;
    ShaderFileSystem files;
    ASSERT_TRUE(LoadTestShaderSources(files));
    auto motion =
        CompileShaderTechnique(files, info.backend, {{"aurora/materials/Motion.slang", "VSMain"}, {"aurora/materials/Motion.slang", "FSMain"}});
    ASSERT_TRUE(std::holds_alternative<RenderTechniqueData>(motion));
    const auto materialFor = [&](uint64_t revision, const std::string &value) {
        const std::string source = R"(
#include <aurora/pipeline/OpaquePass.slangh>
#include <aurora/materials/DrawPushConstants.slangh>
#include <aurora/pipeline/MaterialBlock.slangh>
float4 VSMain(float3 p : POSITION) : SV_Position {
    return mul(gOpaquePass.viewProjection, mul(LoadSceneObjectWorld(gDrawPush.objectIndex), float4(p, 1)));
}
float4 FSMain() : SV_Target { return float4(float3()" +
                                   value + R"(), 1); }
)";
        auto program                       = CompileHostRaster(renderer->GetInfo(), source);
        program.depth                      = {true, true, CompareOp::LESS_OR_EQUAL};
        auto mat                           = TestSceneMaterial(std::move(program), {1, 1, 1, 1});
        auto technique                     = mat.techniques.front();
        technique.tag                      = Name("motion");
        technique.program                  = std::get<RenderTechniqueData>(motion);
        technique.program.parameterAliases = mat.techniques.front().program.parameterAliases;
        technique.program.depth            = {true, false, CompareOp::EQUAL};
        mat.techniques.push_back(std::move(technique));
        (void)PublishMaterialResource(Key(1202, revision), std::move(mat));
        return Key(1202, revision);
    };
    TestEntity object;
    object.mesh        = {Key(1201), 1};
    object.material    = {materialFor(1, "6e4"), 1};
    object.world.v[14] = .5f;
    (void)PublishMeshResource(Key(1201), Mesh());
    auto initial = Scene();
    initial->commands.emplace_back(object.Create({scene, {0, 1}}));
    Submit(std::move(initial));
    Complete(sequence, 60s);
    SceneViewSettings settings;
    settings.hdr          = 1;
    settings.exposureMode = RenderExposureMode::EV100;
    settings.tsaa.mode    = SceneTsaaMode::TSAA;
    settings.tsaa.debug   = SceneTsaaDebug::HISTORY_WEIGHT;
    const auto sample     = [&](std::vector<RenderCommand> commands = {}) {
        auto packet = Packet(std::move(commands));
        packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
        packet->readbacks.push_back(viewport);
        Submit(std::move(packet));
        Complete(sequence, 60s);
        if (!Until([&] { return Pixels(sequence, viewport) != nullptr; })) {
            ADD_FAILURE() << "Missing numeric TSAA readback";
            return -1;
        }
        return int(Pixels(sequence, viewport)->bytes[(4 * 8 + 4) * 4]);
    };
    EXPECT_EQ(sample(), 0);
    EXPECT_GT(sample(), 120);
    EXPECT_GT(sample(), 120);
    uint64_t revision = 1;
    for (const char *invalid : {"asfloat(0x7fc00000u)", "asfloat(0x7f800000u)", "asfloat(0xff800000u)"}) {
        SCOPED_TRACE(invalid);
        ++revision;
        object.material = {materialFor(revision, invalid), revision};
        EXPECT_EQ(sample({SetRenderMesh{{scene, {0, 1}}, object.MeshDesc(), revision}}), 0);
        EXPECT_EQ(sample(), 0);
        settings.tsaa.debug = SceneTsaaDebug::COMPOSITE;
        EXPECT_EQ(sample(), 0);
        settings.tsaa.debug = SceneTsaaDebug::HISTORY_WEIGHT;
    }
    for (const char *finite : {"0", ".25", "6e4"}) {
        SCOPED_TRACE(finite);
        ++revision;
        object.material = {materialFor(revision, finite), revision};
        EXPECT_EQ(sample({SetRenderMesh{{scene, {0, 1}}, object.MeshDesc(), revision}}), 0);
        EXPECT_GT(sample(), 120);
        EXPECT_GT(sample(), 120);
    }
    Stop();
}

TEST_P(RendererRuntimeFeatureTest, TsaaSkinnedAcceptedPaletteAndIncompatibleSurfaceCoverage)
{
    ShaderCompilerSlang compiler;
    auto               *previousCompiler = ShaderCompilerFactory::Get().GetCompiler();
    ShaderCompilerFactory::Get().Register(&compiler);
    ScopeExit restoreCompiler{[&] { ShaderCompilerFactory::Get().Register(previousCompiler); }};
    auto      mesh = TsaaSkinnedMesh(renderer->GetInfo());
    mesh.lods.push_back(mesh.lods.front());
    mesh.lods.back().screenSizeThreshold = 0.8f;
    const std::vector<float> lodDistances{.75f};
    auto                     material = TsaaMotionMaterial(renderer->GetInfo(), mesh, true);
    const auto               meshKey  = Key(1201);
    const auto               matKey   = Key(1202);
    (void)PublishMeshResource(meshKey, mesh, lodDistances);
    (void)PublishMaterialResource(matKey, material);
    auto pose                = std::make_shared<RenderSkinningData>();
    pose->binding            = {meshKey.product,
                                Uuid::CreateWithSeed(7101),
                                Uuid::CreateWithSeed(7102),
                                1,
                                1,
                                1,
                                123,
                                Uuid::CreateWithSeed(7103),
                                Uuid::CreateWithSeed(7104),
                                Uuid::CreateWithSeed(7105)};
    pose->worldEpoch         = Uuid::CreateWithSeed(7106);
    pose->instanceGeneration = Uuid::CreateWithSeed(7107);
    pose->poseRevision       = 1;
    pose->matrices.assign(4, RenderIdentityMatrix());
    pose->bounds = {{-.8f, -.8f, 0}, {.8f, .8f, 0}};
    TestEntity object;
    object.mesh             = {meshKey, 1};
    object.material         = {matKey, 1};
    object.world.v[14]      = .5f;
    object.skinning         = pose;
    uint64_t objectRevision = 0, outputRevision = 1;
    auto     initial = Scene();
    initial->commands.push_back(ResizeViewport{viewport, {64, 48}, outputRevision});
    initial->commands.push_back(object.Create({scene, {0, 1}}));
    Submit(std::move(initial));
    Complete(sequence, 60s);
    SceneViewSettings settings;
    settings.hdr             = 1;
    settings.tsaa.mode       = SceneTsaaMode::TSAA;
    settings.tsaa.debug      = SceneTsaaDebug::HISTORY_WEIGHT;
    settings.tsaa.statistics = true;
    const auto statistics    = [&]() -> const FrameImageStatistics    *{
        for (const auto &event : events)
            if (const auto *completed = std::get_if<FrameCompleted>(&event); completed && completed->sequence == sequence)
                for (const auto &entry : completed->imageStatistics)
                    if (entry.feature == Name("scene.tsaa") && entry.view == view)
                        return &entry;
        return nullptr;
    };
    const auto makeMeshResident = [&](RenderResourceKey key, const MeshGeometryData &geom) {
        const auto firstEvent = events.size();
        (void)PublishMeshResource(key, geom, lodDistances);
        auto packet = Packet();
        packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
        Submit(std::move(packet));
        Complete(sequence, 60s);
        return Until([&] {
            return std::ranges::any_of(std::span(events).subspan(firstEvent), [&](const auto &event) {
                const auto *state = std::get_if<ResourceStateChanged>(&event);
                return state && state->resource == key && state->state == ResidencyState::RESIDENT;
            });
        });
    };
    const auto makeMaterialResident = [&](RenderResourceKey key, const RenderMaterialData &matData) {
        const auto firstEvent = events.size();
        (void)PublishMaterialResource(key, matData);
        auto packet = Packet();
        packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
        Submit(std::move(packet));
        Complete(sequence, 60s);
        return Until([&] {
            return std::ranges::any_of(std::span(events).subspan(firstEvent), [&](const auto &event) {
                const auto *state = std::get_if<ResourceStateChanged>(&event);
                return state && state->resource == key && state->state == ResidencyState::RESIDENT;
            });
        });
    };
    const auto sample = [&](std::vector<RenderCommand> commands = {}) {
        auto frame = Packet(std::move(commands));
        frame->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
        frame->readbacks.push_back(viewport);
        Submit(std::move(frame));
        Complete(sequence, 60s);
        if (!Until([&] { return Pixels(sequence, viewport) != nullptr; })) {
            ADD_FAILURE() << "Missing skinned TSAA readback";
            return std::array<int, 3>{-1, -1, -1};
        }
        const auto &bytes = Pixels(sequence, viewport)->bytes;
        const auto  at    = (24 * 64 + 32) * 4;
        return std::array<int, 3>{bytes[at], bytes[at + 1], bytes[at + 2]};
    };
    const auto updateSkin     = [&] { return SetRenderSkinning{{scene, {0, 1}}, object.skinning, ++objectRevision}; };
    const auto translatedPose = [&](float leftX, float rightX, float y = 0.f) {
        pose = std::make_shared<RenderSkinningData>(*pose);
        ++pose->poseRevision;
        pose->matrices[0].v[12] = leftX;
        pose->matrices[2].v[12] = rightX;
        pose->matrices[0].v[13] = pose->matrices[2].v[13] = y;
        object.skinning                                   = pose;
    };
    EXPECT_EQ(sample()[0], 0);
    EXPECT_GT(sample()[0], 120);
    settings.tsaa.debug   = SceneTsaaDebug::MOTION;
    const auto stationary = sample();
    EXPECT_NEAR(stationary[0], 156, 2);
    EXPECT_NEAR(stationary[1], 156, 2);
    for (uint32_t phase = 0; phase < 8; ++phase) {
        const auto still = sample();
        EXPECT_NEAR(still[0], stationary[0], 1);
        EXPECT_NEAR(still[1], stationary[1], 1);
    }
    translatedPose(.125f, .125f);
    const auto right = sample({updateSkin()});
    EXPECT_LT(right[0], stationary[0] - 50);
    EXPECT_NEAR(right[1], stationary[1], 1);
    EXPECT_NEAR(sample()[0], stationary[0], 1);
    translatedPose(.125f, .25f);
    const auto  deformed           = sample({updateSkin()});
    const auto *deformedStatistics = statistics();
    ASSERT_TRUE(deformedStatistics);
    const auto phaseValue = std::ranges::find_if(deformedStatistics->values, [](const auto &value) { return value.name == Name("phase"); });
    ASSERT_NE(phaseValue, deformedStatistics->values.end());
    constexpr std::array<float, 8> jitterX{0, -.25f, .25f, -.375f, .125f, -.125f, .375f, -.4375f};
    ASSERT_LT(phaseValue->value, jitterX.size());
    const float jitter = jitterX[phaseValue->value];
    // Equal-depth ties select the upper-left tap; interpolate the right bone's .125 displacement there.
    const float surfaceX      = std::floor(32.5f + jitter) - 1.f;
    const float worldX        = 2.f * (surfaceX + .5f - jitter) / 64.f - 1.f;
    const float rightWeight   = (worldX + .375f) / 1.125f;
    const float debugLinear   = .5f - .125f * rightWeight * .5f * 8.f;
    const float displayLinear = debugLinear / (1.f + debugLinear);
    const float expected      = 255.f * (1.055f * std::pow(displayLinear, 1.f / 2.4f) - .055f);
    EXPECT_NEAR(deformed[0], expected, 1.f);
    EXPECT_NEAR(deformed[1], stationary[1], 1);
    translatedPose(.125f, .25f, .125f);
    EXPECT_GT(sample({updateSkin()})[1], stationary[1] + 20);
    EXPECT_NEAR(sample()[1], stationary[1], 1);

    auto omitted = Packet({ResizeViewport{viewport, {0, 0}, ++outputRevision}});
    translatedPose(-.125f, 0, .125f);
    omitted->commands.push_back(updateSkin());
    Submit(std::move(omitted));
    Complete(sequence);
    translatedPose(0, .125f, .125f);
    const auto restored = sample({ResizeViewport{viewport, {64, 48}, ++outputRevision}, updateSkin()});
    // The accepted pose was at +.125/+ .25; the unrendered intermediate moved the opposite way.
    EXPECT_GT(restored[0], stationary[0] + 20);

    settings.tsaa.debug = SceneTsaaDebug::HISTORY_WEIGHT;
    EXPECT_GT(sample()[0], 120);
    ++object.visibility.temporalReset;
    EXPECT_EQ(sample({SetRenderVisibility{{scene, {0, 1}}, object.visibility, ++objectRevision}})[0], 0);
    EXPECT_GT(sample()[0], 120);
    pose                     = std::make_shared<RenderSkinningData>(*pose);
    pose->instanceGeneration = Uuid::CreateWithSeed(7108);
    object.skinning          = pose;
    EXPECT_EQ(sample({updateSkin()})[0], 0);
    EXPECT_GT(sample()[0], 120);
    pose = std::make_shared<RenderSkinningData>(*pose);
    ++pose->binding.skinRevision;
    object.skinning = pose;
    EXPECT_EQ(sample({updateSkin()})[0], 0);
    EXPECT_GT(sample()[0], 120);

    const auto revisedMatKey = Key(1202, 2);
    ASSERT_TRUE(makeMaterialResident(revisedMatKey, material));
    object.material = {revisedMatKey, 2};
    EXPECT_EQ(sample({SetRenderMesh{{scene, {0, 1}}, object.MeshDesc(), ++objectRevision}})[0], 0);
    EXPECT_GT(sample()[0], 120);
    const auto revisedMeshKey = Key(1201, 2);
    ASSERT_TRUE(makeMeshResident(revisedMeshKey, mesh));
    object.mesh                = {revisedMeshKey, 2};
    pose                       = std::make_shared<RenderSkinningData>(*pose);
    pose->binding.meshRevision = 2;
    object.skinning            = pose;
    EXPECT_EQ(sample({SetRenderMesh{{scene, {0, 1}}, object.MeshDesc(), ++objectRevision}, updateSkin()})[0], 0);
    EXPECT_GT(sample()[0], 120);

    ViewDesc camera;
    camera.scene            = scene;
    camera.output           = viewport;
    camera.cameraPosition.z = -1;
    EXPECT_EQ(sample({UpdateView{view, camera, 1}})[0], 0);
    EXPECT_GT(sample()[0], 120);
    camera.cameraPosition.z = 0;
    EXPECT_EQ(sample({UpdateView{view, camera, 2}})[0], 0);
    EXPECT_GT(sample()[0], 120);

    settings.tsaa.debug = SceneTsaaDebug::VALIDITY;
    sample({DestroyRenderEntity{{scene, {0, 1}}}});
    ASSERT_TRUE(Until([&] {
        return std::ranges::any_of(events, [&](const auto &event) {
            const auto *destroyed = std::get_if<EntityDestroyed>(&event);
            return destroyed && destroyed->entity == (RenderEntityRef{scene, {0, 1}});
        });
    }));
    EXPECT_EQ(sample({object.Create({scene, {0, 2}})})[0], 0);
    ASSERT_TRUE(statistics());
    EXPECT_GT(statistics()->bins[static_cast<uint32_t>(SceneTsaaRejectReason::INVALID_MOTION)], 0u);
    EXPECT_GT(sample()[0], 180);
    settings.tsaa.debug = SceneTsaaDebug::COMPOSITE;
    EXPECT_GT(sample()[0], 180);
    settings.tsaa.debug = SceneTsaaDebug::HISTORY_WEIGHT;

    ASSERT_EQ(pose->matrices.size(), 4u);
    auto unsupported = material;
    unsupported.techniques.resize(1);
    const auto unsupportedKey = Key(1202, 3);
    (void)PublishMaterialResource(unsupportedKey, std::move(unsupported));
    object.material = {unsupportedKey, 3};
    EXPECT_EQ(sample({SetRenderMesh{{scene, {0, 2}}, object.MeshDesc(), 1}})[0], 0);
    ASSERT_TRUE(statistics());
    EXPECT_EQ(statistics()->bins[static_cast<uint32_t>(SceneTsaaRejectReason::UNKNOWN_RESPONSE)], 64u * 48u);
    EXPECT_EQ(sample()[0], 0);
    Stop();
}

TEST_P(RendererRuntimeFeatureTest, TsaaDisocclusionPreviousDepthNearPlaneAndHistoryFootprint)
{
    ShaderCompilerSlang compiler;
    auto               *previousCompiler = ShaderCompilerFactory::Get().GetCompiler();
    ShaderCompilerFactory::Get().Register(&compiler);
    ScopeExit  restoreCompiler{[&] { ShaderCompilerFactory::Get().Register(previousCompiler); }};
    auto       mesh     = Mesh();
    auto       material = TsaaMotionMaterial(renderer->GetInfo(), mesh, false);
    const auto meshKey  = Key(1201);
    const auto matKey   = Key(1202);
    (void)PublishMeshResource(meshKey, std::move(mesh));
    (void)PublishMaterialResource(matKey, std::move(material));
    TestEntity background;
    background.mesh       = {meshKey, 1};
    background.material   = {matKey, 1};
    background.world.v[0] = background.world.v[5] = 4;
    background.world.v[14]                        = .75f;
    auto foreground                               = background;
    foreground.world.v[0] = foreground.world.v[5] = .5f;
    foreground.world.v[14]                        = .25f;
    auto initial                                  = Scene();
    initial->commands.push_back(ResizeViewport{viewport, {64, 48}, 1});
    initial->commands.push_back(background.Create({scene, {0, 1}}));
    initial->commands.push_back(foreground.Create({scene, {1, 1}}));
    Submit(std::move(initial));
    Complete(sequence, 60s);
    SceneViewSettings settings;
    settings.hdr        = 1;
    settings.tsaa.mode  = SceneTsaaMode::TSAA;
    settings.tsaa.debug = SceneTsaaDebug::HISTORY_WEIGHT;
    const auto pixel    = [&](uint32_t x, uint32_t y) {
        const auto *readback = Pixels(sequence, viewport);
        return readback ? int(readback->bytes[(y * 64 + x) * 4]) : -1;
    };
    const auto render = [&](std::vector<RenderCommand> commands = {}) {
        auto packet = Packet(std::move(commands));
        packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
        packet->readbacks.push_back(viewport);
        Submit(std::move(packet));
        Complete(sequence, 60s);
        EXPECT_TRUE(Until([&] { return Pixels(sequence, viewport) != nullptr; }));
        return pixel(32, 24);
    };
    uint64_t   objectRevision = 0, viewRevision = 0;
    const auto move = [&] { return SetRenderTransform{{scene, {1, 1}}, foreground.world, ++objectRevision}; };
    EXPECT_EQ(render(), 0);
    EXPECT_GT(render(), 120);
    foreground.world.v[12] = 1.5f;
    EXPECT_EQ(render({move()}), 0);
    EXPECT_GT(render(), 120);
    foreground.world.v[12] = 0;
    EXPECT_EQ(render({move()}), 0);
    EXPECT_GT(render(), 120);
    ViewDesc camera;
    camera.scene            = scene;
    camera.output           = viewport;
    camera.view.v[14]       = .1f;
    camera.cameraPosition.z = -.1f;
    EXPECT_GT(render({UpdateView{view, camera, ++viewRevision}}), 120);

    camera.view.v[14] = camera.cameraPosition.z = 0;
    foreground.world.v[14]                      = -.02f;
    EXPECT_EQ(render({UpdateView{view, camera, ++viewRevision}, move()}), 0);
    EXPECT_GT(render(), 120);
    foreground.world.v[14] = .02f;
    settings.tsaa.debug    = SceneTsaaDebug::VALIDITY;
    EXPECT_EQ(render({move()}), 0);
    EXPECT_GT(render(), 180);
    settings.tsaa.debug = SceneTsaaDebug::HISTORY_WEIGHT;
    EXPECT_GT(render(), 120);

    camera.view.v[12]       = 1.5f;
    camera.cameraPosition.x = -1.5f;
    EXPECT_EQ(render({UpdateView{view, camera, ++viewRevision}}), 0);
    EXPECT_GT(render(), 120);
    for (uint32_t phase = 0; phase < 8; ++phase) {
        EXPECT_GT(render(), 120);
        EXPECT_GT(pixel(63, 24), 120);
        EXPECT_GT(pixel(61, 24), 120);
    }
    // Pan right slightly so the rightmost column genuinely reprojects past the previous image border.
    camera.view.v[12]       = 1.4f;
    camera.cameraPosition.x = -1.4f;
    EXPECT_GT(render({UpdateView{view, camera, ++viewRevision}}), 120);
    EXPECT_EQ(pixel(63, 24), 0);
    Stop();
}

TEST_P(RendererRuntimeFeatureTest, TsaaMotionInterpolatesSignedPreviousDepthAcrossCameraPlane)
{
    ShaderCompilerSlang compiler;
    auto               *previousCompiler = ShaderCompilerFactory::Get().GetCompiler();
    ShaderCompilerFactory::Get().Register(&compiler);
    ScopeExit                     restoreCompiler{[&] { ShaderCompilerFactory::Get().Register(previousCompiler); }};
    constexpr Extent2D            extent{128, 128};
    constexpr uint32_t            sampleX = 64, sampleY = 89;
    const std::array<Vector3, 3>  vertices = {Vector3{0.f, .8f, -.05f}, Vector3{-.8f, -.8f, .15f}, Vector3{.8f, -.8f, .15f}};
    const std::array<uint16_t, 3> indices  = {0, 2, 1};
    auto                          built    = MeshBuilder().SetPositions(vertices).SetIndices(indices).Build();
    ASSERT_TRUE(std::holds_alternative<MeshGeometryData>(built));
    auto       mesh     = std::get<MeshGeometryData>(std::move(built));
    auto       material = TsaaMotionMaterial(renderer->GetInfo(), mesh, false);
    const auto meshKey  = Key(1201);
    const auto matKey   = Key(1202);
    (void)PublishMeshResource(meshKey, std::move(mesh));
    (void)PublishMaterialResource(matKey, std::move(material));
    TestEntity object;
    object.mesh     = {meshKey, 1};
    object.material = {matKey, 1};
    const ViewportId diagnostic{1, 1};
    ViewDesc         camera;
    camera.scene  = scene;
    camera.output = diagnostic;
    auto initial  = Scene();
    initial->commands.push_back(ResizeViewport{viewport, extent, 1});
    initial->commands.push_back(CreateViewport{diagnostic, {ViewportKind::OFFSCREEN, extent}});
    initial->commands.push_back(CreateView{{1, 1}, camera});
    initial->commands.push_back(object.Create({scene, {0, 1}}));
    Submit(std::move(initial));
    Complete(sequence, 60s);
    SceneViewSettings settings{.hdr = 1};
    settings.tsaa.mode       = SceneTsaaMode::TSAA;
    settings.tsaa.statistics = true;
    const auto render        = [&](std::vector<RenderCommand> commands = {}) {
        auto packet         = Packet(std::move(commands));
        settings.tsaa.debug = SceneTsaaDebug::HISTORY_WEIGHT;
        packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
        settings.tsaa.debug = SceneTsaaDebug::REJECTION_REASON;
        packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), diagnostic, settings));
        packet->readbacks = {viewport, diagnostic};
        Submit(std::move(packet));
        Complete(sequence, 60s);
        return Until([&] { return Pixels(sequence, viewport) && Pixels(sequence, diagnostic); });
    };
    const auto at = (sampleY * extent.width + sampleX) * 4;
    ASSERT_TRUE(render());
    EXPECT_EQ(Pixels(sequence, viewport)->bytes[at], 0);
    ASSERT_TRUE(render());
    EXPECT_GT(Pixels(sequence, viewport)->bytes[at], 120);

    const float worldY                = 1.f - 2.f * (float(sampleY) + .5f) / float(extent.height);
    const float topWeight             = (worldY + .8f) / 1.6f;
    const float signedPreviousZ       = -.05f * topWeight + .15f * (1.f - topWeight);
    const float interpolatedAbsoluteZ = .05f * topWeight + .15f * (1.f - topWeight);
    ASSERT_GT(signedPreviousZ, 0.f);
    ASSERT_GT(interpolatedAbsoluteZ - signedPreviousZ, .02f);
    // The selected visible fragment was in front of the old camera although one old vertex was behind it.
    object.world.v[14] = .2f;
    ASSERT_TRUE(render({SetRenderTransform{{scene, {0, 1}}, object.world, 1}}));
    EXPECT_GT(Pixels(sequence, viewport)->bytes[at], 120);
    const auto &reason = Pixels(sequence, diagnostic)->bytes;
    EXPECT_EQ(reason[at], 0);
    EXPECT_NEAR(reason[at + 1], 156, 2);
    EXPECT_EQ(reason[at + 2], 0);
    const FrameImageStatistics *statistics = nullptr;
    for (const auto &event : events)
        if (const auto *completed = std::get_if<FrameCompleted>(&event); completed && completed->sequence == sequence)
            for (const auto &entry : completed->imageStatistics)
                if (entry.feature == Name("scene.tsaa") && entry.view == view)
                    statistics = &entry;
    ASSERT_TRUE(statistics);
    EXPECT_GT(statistics->bins[static_cast<uint32_t>(SceneTsaaRejectReason::ACCEPTED)], 0u);
    EXPECT_GT(statistics->bins[static_cast<uint32_t>(SceneTsaaRejectReason::INVALID_MOTION)], 0u);
    Stop();
}

TEST_P(RendererRuntimeFeatureTest, TsaaMotionUsesAllSurfaceRotationsAndMirrorsAtAcquiredExtent)
{
    ShaderCompilerSlang compiler;
    auto               *previousCompiler = ShaderCompilerFactory::Get().GetCompiler();
    ShaderCompilerFactory::Get().Register(&compiler);
    ScopeExit  restoreCompiler{[&] { ShaderCompilerFactory::Get().Register(previousCompiler); }};
    auto       mesh     = Mesh();
    auto       material = TsaaMotionMaterial(renderer->GetInfo(), mesh, false);
    const auto meshKey  = Key(1201);
    const auto matKey   = Key(1202);
    (void)PublishMeshResource(meshKey, std::move(mesh));
    (void)PublishMaterialResource(matKey, std::move(material));
    auto                                initial = Scene();
    std::shared_ptr<MappedSceneFeature> mapped;
    for (auto &command : initial->featureCommands)
        if (auto *registration = std::get_if<RegisterRenderFeature>(&command)) {
            mapped                = std::make_shared<MappedSceneFeature>(registration->feature, info.backend);
            registration->feature = mapped;
        }
    ASSERT_TRUE(mapped);
    TestEntity object;
    object.mesh        = {meshKey, 1};
    object.material    = {matKey, 1};
    object.world.v[14] = .5f;
    initial->commands.push_back(object.Create({scene, {0, 1}}));
    initial->commands.push_back(ResizeViewport{viewport, {48, 32}, 1});
    Submit(std::move(initial));
    Complete(sequence, 60s);
    SceneViewSettings settings;
    settings.hdr        = 1;
    settings.tsaa.mode  = SceneTsaaMode::TSAA;
    settings.tsaa.debug = SceneTsaaDebug::MOTION;
    Extent2D   extent{48, 32};
    const auto render = [&](std::vector<RenderCommand> commands = {}) {
        auto frame = Packet(std::move(commands));
        frame->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
        frame->readbacks.push_back(viewport);
        Submit(std::move(frame));
        Complete(sequence, 60s);
        if (!Until([&] { return Pixels(sequence, viewport) != nullptr; })) {
            ADD_FAILURE() << "Missing mapped TSAA readback";
            return std::array<int, 2>{-1, -1};
        }
        const auto *pixels = Pixels(sequence, viewport);
        EXPECT_EQ(pixels->extent.width, extent.width);
        EXPECT_EQ(pixels->extent.height, extent.height);
        const auto at = (extent.height / 2 * extent.width + extent.width / 2) * 4;
        return std::array<int, 2>{pixels->bytes[at], pixels->bytes[at + 1]};
    };
    struct MappingCase {
        SurfaceTransform transform;
        Vector2          previousForRight, previousForUp;
    };
    constexpr float   displacement = .0625f;
    const MappingCase mappings[]{{SurfaceTransform::IDENTITY, {-displacement, 0}, {0, displacement}},
                                 {SurfaceTransform::ROTATE_90, {0, -displacement}, {-displacement, 0}},
                                 {SurfaceTransform::ROTATE_180, {displacement, 0}, {0, -displacement}},
                                 {SurfaceTransform::ROTATE_270, {0, displacement}, {displacement, 0}},
                                 {SurfaceTransform::MIRROR, {displacement, 0}, {0, displacement}},
                                 {SurfaceTransform::MIRROR_ROTATE_90, {0, displacement}, {-displacement, 0}},
                                 {SurfaceTransform::MIRROR_ROTATE_180, {-displacement, 0}, {0, -displacement}},
                                 {SurfaceTransform::MIRROR_ROTATE_270, {0, -displacement}, {displacement, 0}}};
    uint64_t          revision = 0;
    for (const auto &mapping : mappings) {
        SCOPED_TRACE(static_cast<uint32_t>(mapping.transform));
        mapped->transform  = mapping.transform;
        object.world.v[12] = object.world.v[13] = 0;
        render({SetRenderTransform{{scene, {0, 1}}, object.world, ++revision}});
        const auto baseline = render();
        EXPECT_NEAR(baseline[0], 156, 2);
        EXPECT_NEAR(baseline[1], 156, 2);
        for (const bool vertical : {false, true}) {
            object.world.v[vertical ? 13 : 12] += .125f;
            const auto moved    = render({SetRenderTransform{{scene, {0, 1}}, object.world, ++revision}});
            const auto expected = vertical ? mapping.previousForUp : mapping.previousForRight;
            for (uint32_t axis = 0; axis < 2; ++axis) {
                const float component = axis ? expected.y : expected.x;
                const int   encoded   = component < 0 ? 0 : component > 0 ? 188 : 156;
                EXPECT_NEAR(moved[axis], encoded, 2);
            }
            const auto stopped = render();
            EXPECT_NEAR(stopped[0], baseline[0], 1);
            EXPECT_NEAR(stopped[1], baseline[1], 1);
        }
    }
    settings.tsaa.debug = SceneTsaaDebug::JITTER_PHASE;
    extent              = {70, 38};
    EXPECT_EQ(render({ResizeViewport{viewport, extent, 2}})[0], 0);
    EXPECT_GT(render()[0], 0);
    settings.tsaa.debug = SceneTsaaDebug::MOTION;
    for (uint32_t phase = 0; phase < 8; ++phase) {
        const auto still = render();
        EXPECT_NEAR(still[0], 156, 2);
        EXPECT_NEAR(still[1], 156, 2);
    }
    Stop();
}

TEST_P(RendererRuntimeVulkanTest, TsaaNativeAcquireExtentChangeSkipsFrozenFrameAndSeedsNewMapping)
{
    ShaderCompilerSlang compiler;
    auto               *previousCompiler = ShaderCompilerFactory::Get().GetCompiler();
    ShaderCompilerFactory::Get().Register(&compiler);
    ScopeExit restoreCompiler{[&] { ShaderCompilerFactory::Get().Register(previousCompiler); }};
    struct WindowGuard {
        HWND handle = nullptr;
        ~WindowGuard()
        {
            if (handle)
                DestroyWindow(handle);
        }
    } window;
    WNDCLASSW cls{};
    cls.lpfnWndProc   = DefWindowProcW;
    cls.hInstance     = GetModuleHandleW(nullptr);
    cls.lpszClassName = L"AuroraTsaaAcquireExtent";
    RegisterClassW(&cls);
    window.handle = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, cls.lpszClassName, L"TSAA acquire extent", WS_POPUP, 0, 0, 80, 40, nullptr,
                                    nullptr, cls.hInstance, nullptr);
    ASSERT_TRUE(window.handle);
    ShowWindow(window.handle, SW_SHOWNOACTIVATE);
    RotatedSurfaceProbe surface(*static_cast<VulkanDevice *>(Instance::Get()->GetDevice()), [&] { Stop(); });
    struct PrepareGate  final : IFrameGraphFeature {
        Name GetName() const override
        {
            return Name("tsaa.acquire.gate");
        }
        FrameOperationResult Prepare(FrameFeaturePrepareContext &) override
        {
            if (hold.load()) {
                entered = true;
                while (hold.load())
                    std::this_thread::sleep_for(1ms);
            }
            return FrameOperationComplete{};
        }
        FrameOperationResult BuildFrame(FrameGraphBuildContext &, const FrameExtensionPayload &) override
        {
            return FrameOperationComplete{};
        }
        void OnFrameDiscarded(uint64_t sequence) override
        {
            discarded = sequence;
        }
        std::atomic_bool     hold = false, entered = false;
        std::atomic_uint64_t discarded = 0;
    };
    auto         gate = std::make_shared<PrepareGate>();
    ScopeExit    releaseGate{[&] { gate->hold = false; }};
    ViewportDesc output;
    output.kind         = ViewportKind::NATIVE_WINDOW;
    output.extent       = {80, 40};
    output.nativeWindow = reinterpret_cast<uintptr_t>(window.handle);
    ViewDesc camera;
    camera.scene  = scene;
    camera.output = viewport;
    auto initial  = Packet({CreateScene{scene, {}}, CreateViewport{viewport, output}, CreateView{view, camera}});
    ASSERT_FALSE(RegisterScenePass(*initial, {63, 1}, TestShaderSources()));
    initial->featureCommands.push_back(RegisterRenderFeature{{62, 1}, gate->GetName(), gate});
    SceneViewSettings settings;
    settings.hdr             = 1;
    settings.tsaa.mode       = SceneTsaaMode::TSAA;
    settings.tsaa.statistics = true;
    initial->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
    Submit(std::move(initial));
    Complete(sequence, 60s);
    const auto statistics = [&]() -> const FrameImageStatistics * {
        for (const auto &event : events)
            if (const auto *completed = std::get_if<FrameCompleted>(&event); completed && completed->sequence == sequence)
                for (const auto &value : completed->imageStatistics)
                    if (value.feature == Name("scene.tsaa") && value.view == view)
                        return &value;
        return nullptr;
    };
    const auto render = [&] {
        auto packet = Packet();
        packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
        Submit(std::move(packet));
        Complete(sequence, 60s);
    };
    for (uint32_t retry = 0; retry < 8 && !statistics(); ++retry)
        render();
    ASSERT_TRUE(statistics());
    render();
    ASSERT_TRUE(statistics());
    gate->hold  = true;
    auto frozen = Packet();
    frozen->extensions.push_back(SceneViewInput(Name("aurora.scene"), viewport, settings));
    Submit(std::move(frozen));
    ASSERT_TRUE(Until([&] { return gate->entered.load(); }));
    ASSERT_TRUE(SetWindowPos(window.handle, nullptr, 0, 0, 96, 56, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
    gate->hold = false;
    Complete(sequence, 60s);
    EXPECT_EQ(gate->discarded, sequence);
    EXPECT_FALSE(statistics());
    for (uint32_t retry = 0; retry < 8 && !statistics(); ++retry)
        render();
    ASSERT_TRUE(statistics());
    EXPECT_EQ(statistics()->extent.width, 96u);
    EXPECT_EQ(statistics()->extent.height, 56u);
    const auto phase = [&] {
        for (const auto &value : statistics()->values)
            if (value.name == Name("phase"))
                return value.value;
        return UINT64_MAX;
    };
    EXPECT_EQ(phase(), 0u);
    render();
    ASSERT_TRUE(statistics());
    EXPECT_EQ(phase(), 1u);
    surface.forcedTransform = VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR;
    render();
    for (uint32_t retry = 0; retry < 8 && !statistics(); ++retry)
        render();
    ASSERT_TRUE(statistics());
    EXPECT_EQ(phase(), 0u);
    Stop();
}

INSTANTIATE_TEST_SUITE_P(WindowsVulkan, RendererRuntimeVulkanTest, testing::Values(0u, 1u));
INSTANTIATE_TEST_SUITE_P(WindowsFeature, RendererRuntimeFeatureTest, testing::Values(0u, 1u, 2u));
