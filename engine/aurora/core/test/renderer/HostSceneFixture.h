//
// Created on 2026/10/17.
//
#pragma once
#include "MaterialBlock.h"
#include "OpaquePass.h"
#include "SceneObjectBatch.h"
#include "ShaderSourcesFixture.h"
#include <aurora/renderer/IRenderer.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/resource/MeshBuilder.h>
#include <aurora/shader/ShaderCacheService.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderResolver.h>
#include <aurora/shader/ShaderTechnique.h>
#include <cstdio>
#include <cstring>
#include <gtest/gtest.h>
#include <mutex>
#include <unordered_map>
namespace sky::aurora {
    struct HostResourceKeyHash {
        size_t operator()(const RenderResourceKey &k) const noexcept
        {
            uint64_t h = 14695981039346656037ull;
            h          = (h ^ k.product.word[0]) * 1099511628211ull;
            h          = (h ^ k.product.word[1]) * 1099511628211ull;
            h          = (h ^ k.revision) * 1099511628211ull;
            h          = (h ^ k.usageVariant) * 1099511628211ull;
            return static_cast<size_t>(h);
        }
    };

    struct HostResourceSet {
        std::vector<RenderMesh>                                                                   meshes;
        std::vector<RenderTexture>                                                                textures;
        std::vector<RenderMaterial>                                                               materials;
        std::vector<RenderMaterialInstance>                                                       instances;
        std::unordered_map<RenderResourceKey, MeshResHandle, HostResourceKeyHash>                 meshHandles;
        std::unordered_map<RenderResourceKey, MaterialInstanceResHandle, HostResourceKeyHash>     materialHandles;

        MeshResHandle FindMeshHandle(const RenderResourceKey &key) const noexcept
        {
            if (const auto it = meshHandles.find(key); it != meshHandles.end()) {
                return it->second;
            }
            return {};
        }

        MaterialInstanceResHandle FindMaterialHandle(const RenderResourceKey &key) const noexcept
        {
            if (const auto it = materialHandles.find(key); it != materialHandles.end()) {
                return it->second;
            }
            return {};
        }

        void Clear()
        {
            materialHandles.clear();
            meshHandles.clear();
            instances.clear();
            materials.clear();
            textures.clear();
            meshes.clear();
        }
    };

    inline MeshGeometryData HostMeshGeometry(Vector3 scale = {1.f, 1.f, 1.f})
    {
        const std::array<Vector3, 4> positions = {
            Vector3{-0.8f * scale.x, -0.8f * scale.y, 0.f * scale.z},
            Vector3{-0.8f * scale.x, 0.8f * scale.y, 0.f * scale.z},
            Vector3{0.8f * scale.x, -0.8f * scale.y, 0.f * scale.z},
            Vector3{0.8f * scale.x, 0.8f * scale.y, 0.f * scale.z},
        };
        const std::array<uint16_t, 6> indices = {0, 1, 2, 2, 1, 3};
        auto                          built   = MeshBuilder().SetPositions(positions).SetIndices(indices).Build();
        EXPECT_TRUE(std::holds_alternative<MeshGeometryData>(built));
        return std::holds_alternative<MeshGeometryData>(built) ? std::get<MeshGeometryData>(std::move(built)) : MeshGeometryData{};
    }

    inline RenderMesh PublishMesh(RenderResourceHost     &host,
                                  const RenderResourceKey &key,
                                  MeshGeometryData         geom,
                                  HostResourceSet         &retain,
                                  std::vector<float>       lodDistances = {})
    {
        auto proxy = host.CreateMeshWithMetadata(std::move(geom), key.product, key.revision, key.usageVariant, std::move(lodDistances));
        if (proxy.IsValid()) {
            retain.meshHandles[key] = proxy.GetHandle();
        }
        retain.meshes.push_back(proxy);
        return proxy;
    }

    inline RenderTexture PublishTexture(RenderResourceHost     &host,
                                        const RenderResourceKey &key,
                                        DecodedTextureData       data,
                                        HostResourceSet         &retain)
    {
        auto proxy = host.CreateTextureWithMetadata(std::move(data), key.product, key.revision, key.usageVariant);
        retain.textures.push_back(proxy);
        return proxy;
    }

    inline RenderMaterial PublishMaterial(RenderResourceHost     &host,
                                          const RenderResourceKey &key,
                                          RenderMaterialData       data,
                                          HostResourceSet         &retain)
    {
        auto proxy = host.CreateMaterialWithData(
            std::make_shared<const RenderMaterialData>(std::move(data)), key.product, key.revision, key.usageVariant);
        if (proxy.IsValid()) {
            retain.materialHandles[key] = proxy.GetDefaultInstance().GetHandle();
        }
        retain.materials.push_back(proxy);
        return proxy;
    }
    inline constexpr const char *HostShaderAttributes = R"(
#ifndef AURORA_DECLARATION_ATTRIBUTES
#define AURORA_DECLARATION_ATTRIBUTES
[__AttributeUsage(_AttributeTargets.Var)]
struct AuroraResourceAttribute { int logicalSet; int logicalBinding; string owner; };
[__AttributeUsage(_AttributeTargets.Var)]
struct AuroraFieldAttribute { string path; };
#endif
)";

    inline RenderTechniqueData CompileHostRaster(RendererInfo info, const std::string &source)
    {
        const char       *overrideRoot = std::getenv("SKY_SHADER_TEST_SOURCE_ROOT");
        const std::string key          = std::to_string(static_cast<uint32_t>(info.backend)) + '\0' +
                                         std::string(overrideRoot ? overrideRoot : SHADER_TEST_SOURCE_ROOT) + '\0' + source;
        static std::mutex                                           cacheMutex;
        static std::unordered_map<std::string, RenderTechniqueData> cache;
        {
            std::lock_guard lock(cacheMutex);
            if (const auto found = cache.find(key); found != cache.end())
                return found->second;
        }
        auto files = std::make_shared<ShaderFileSystem>();
        if (!LoadTestShaderSources(*files))
            return {.backend = info.backend};
        const std::string fullSource = std::string(HostShaderAttributes) + source;
        const auto target = info.backend == API::DX12 ? ShaderTarget::DXIL : info.backend == API::METAL ? ShaderTarget::MSL : ShaderTarget::SPIRV;
        RenderTechniqueData material;
        material.backend = info.backend;
        auto localCache  = ShaderCacheService::Get().GetDefaultLocalCache();
        if (localCache && ShaderCompilerFactory::Get().GetCompiler() != nullptr) {
            char hashHex[17]{};
            std::snprintf(hashHex, sizeof(hashHex), "%016llx", static_cast<unsigned long long>(HashShaderContent(fullSource)));
            const std::string virtualPath = std::string("fixture/HostRaster_") + hashHex + ".slang";
            if (files->AddVirtualFile(virtualPath, fullSource)) {
                ShaderResolver      resolver(nullptr, nullptr, *files, 0, 0, ShaderResolveMode::DEVELOPMENT, nullptr, localCache);
                ShaderVariantSchema emptySchema;
                bool                ok = true;
                for (const bool vertex : {true, false}) {
                    ShaderResolver::Request request;
                    request.relativePath = virtualPath;
                    request.entry        = vertex ? "VSMain" : "FSMain";
                    request.stage        = vertex ? ShaderStageFlagBit::VS : ShaderStageFlagBit::FS;
                    request.target       = static_cast<uint32_t>(target);
                    request.schema       = &emptySchema;
                    ShaderCompileResult compiled;
                    std::string         error;
                    if (!resolver.ResolveShader(request, compiled, &error)) {
                        ok = false;
                        break;
                    }
                    auto &artifact = vertex ? material.vertex : material.fragment;
                    artifact       = std::make_shared<const ShaderStageArtifact>(std::move(static_cast<ShaderStageArtifact &>(compiled)));
                    if (!MergeShaderReflections(artifact->reflection, material.reflection, error)) {
                        ok = false;
                        break;
                    }
                    if (vertex)
                        material.reflection.vertexInputs = artifact->reflection.vertexInputs;
                }
                if (ok && material.vertex && material.fragment) {
                    std::lock_guard lock(cacheMutex);
                    cache.emplace(key, material);
                    return material;
                }
                material         = {};
                material.backend = info.backend;
            }
        }
        ShaderCompilerSlang compiler;
        for (const bool vertex : {true, false}) {
            ShaderCompileDesc desc{};
            desc.source     = fullSource;
            desc.sourcePath = "fixture/HostRaster.slang";
            desc.fileSystem = files.get();
            desc.entry      = vertex ? "VSMain" : "FSMain";
            desc.stage      = vertex ? ShaderStageFlagBit::VS : ShaderStageFlagBit::FS;
            desc.target     = target;
            ShaderCompileResult compiled;
            const bool success = compiler.Compile(desc, compiled);
            EXPECT_TRUE(success) << compiled.errorInfo;
            if (!success)
                return {};
            auto &artifact = vertex ? material.vertex : material.fragment;
            artifact       = std::make_shared<const ShaderStageArtifact>(std::move(static_cast<ShaderStageArtifact &>(compiled)));
            std::string error;
            const bool  merged = MergeShaderReflections(artifact->reflection, material.reflection, error);
            EXPECT_TRUE(merged) << error;
            if (!merged)
                return {};
            if (vertex)
                material.reflection.vertexInputs = artifact->reflection.vertexInputs;
        }
        {
            std::lock_guard lock(cacheMutex);
            cache.emplace(key, material);
        }
        return material;
    }
    inline RenderMaterialData HostMaterialData(RendererInfo info, bool withView = true, bool dynamicPass = false, bool /*dynamicBatch*/ = true)
    {
        RenderMaterialData result;
        const std::string  source = std::string("#include <aurora/materials/DrawPushConstants.slangh>\n#include <aurora/pipeline/MaterialBlock.slangh>\n") +
                                   (withView ? "#include <aurora/pipeline/OpaquePass.slangh>\n" : "") +
                                   "float4 VSMain(float3 position : POSITION) : SV_Position { return " +
                                   (withView ? "mul(gOpaquePass.viewProjection, mul(LoadSceneObjectWorld(gDrawPush.objectIndex), float4(position, 1)))"
                                             : "mul(LoadSceneObjectWorld(gDrawPush.objectIndex), float4(position, 1))") +
                                   "; }\nfloat4 FSMain() : SV_Target { return gMaterial.tint; }";
        auto &technique = result.techniques.emplace_back();
        technique.tag   = Name("opaque");
        auto &material  = technique.program;
        material        = CompileHostRaster(info, source);
        material.parameterAliases = {{"tint", "gMaterial.tint"}, {"surface", "gMaterial.surface"}};
        const shared::MaterialBlockParams tint{{1, 0, 0, 1}, {.5f, 0, 0, 0}};
        technique.parameters.set    = shared::MaterialBlockBindings::gMaterial.set;
        technique.parameters.values = {{Name("tint"), MakeShaderData(tint.tint)},
                                       {Name("surface"), MakeShaderData(tint.surface)}};
        for (auto &resource : material.reflection.resources) {
            const bool dynamic = resource.set == shared::GetOpaquePassParamsLayout().set && dynamicPass;
            if (dynamic && resource.type == ShaderResourceType::UNIFORM_BUFFER) {
                material.bindingPolicies.push_back({resource.set, resource.binding, ShaderResourceType::UNIFORM_BUFFER_DYNAMIC});
                resource.type = ShaderResourceType::UNIFORM_BUFFER_DYNAMIC;
            }
        }
        return result;
    }

    inline RenderMaterialData TestSceneMaterial(RenderTechniqueData program, const Vector4 &tint)
    {
        RenderMaterialData material;
        auto              &technique = material.techniques.emplace_back();
        technique.tag                = Name("opaque");
        technique.program            = std::move(program);
        technique.program.parameterAliases = {{"tint", "gMaterial.tint"}, {"surface", "gMaterial.surface"}};
        technique.parameters.set          = shared::MaterialBlockBindings::gMaterial.set;
        technique.parameters.values  = {{Name("tint"), MakeShaderData(tint)},
                                        {Name("surface"), MakeShaderData(Vector4{.5f, 0, 0, 0})}};
        return material;
    }

    inline void AddHostMesh(FramePacket &packet, SceneId scene, IRenderer &renderer, HostResourceSet &retain)
    {
        const auto              info = renderer.GetInfo();
        const RenderResourceKey meshKey{Uuid::CreateWithSeed(1201), 1, 1};
        const RenderResourceKey matKey{Uuid::CreateWithSeed(1202), 1, 1};
        auto                    host = renderer.GetResourceHost();
        ASSERT_TRUE(host);
        auto meshProxy = PublishMesh(*host, meshKey, HostMeshGeometry(), retain);
        auto matProxy  = PublishMaterial(*host, matKey, HostMaterialData(info), retain);
        CreateRenderEntity entity;
        entity.id   = {scene, {0, 1}};
        entity.mesh = RenderMeshDesc{.mesh           = {meshKey, 1},
                                     .material       = {matKey, 1},
                                     .meshHandle     = meshProxy.GetHandle(),
                                     .materialHandle = matProxy.GetDefaultInstance().GetHandle()};
        packet.commands.push_back(std::move(entity));
    }
} // namespace sky::aurora
