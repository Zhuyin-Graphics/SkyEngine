#include "plugins/first/shaders/ToonPass.h"
#include "plugins/second/shaders/ToonPass.h"
#include <aurora/rdg/FrameBindings.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <gtest/gtest.h>
#include <unordered_map>

using namespace sky::aurora;

namespace {
    struct ExternalShaderRecord {
        std::shared_ptr<ShaderReflection>     reflection;
        std::shared_ptr<ShaderParameterTable> parameters;
    };

    ExternalShaderRecord MakeExternalShaderRecord(const ShaderReflection &value)
    {
        auto refl            = std::make_shared<ShaderReflection>(value);
        refl->kind           = ShaderReflectionKind::PROGRAM;
        refl->bindingModel   = ShaderBindingModel::VULKAN_DESCRIPTORS;
        refl->complete       = true;
        refl->stages         = ShaderStageFlagBit::FS;
        refl->declarations   = refl->resources;
        refl->declaredBlocks = refl->blocks;
        for (auto &resource : refl->resources) {
            resource.stages           = ShaderStageFlagBit::FS;
            resource.declarationOwner = "test/external-pass";
            refl->nativeBindings.push_back({resource.set, resource.binding, ShaderStageFlagBit::FS, resource.binding,
                                            ShaderNativeCategory::DESCRIPTOR, resource.set, resource.count});
        }
        for (auto &resource : refl->declarations)
            resource.declarationOwner = "test/external-pass";
        auto        params = std::make_shared<ShaderParameterTable>();
        std::string error;
        BuildShaderParameterTable(*refl, 1, {}, *params, error);
        return {std::move(refl), std::move(params)};
    }

    class ExternalPassServices final : public FrameGraphServices {
    public:
        ShaderHandle RegisterShader(const ShaderReflection &value)
        {
            const ShaderHandle handle{nextShaderId++, 1, 1};
            shaders.emplace(handle, MakeExternalShaderRecord(value));
            return handle;
        }
        const FrameBuildInputs &GetInputs() const override { return inputs; }
        std::optional<FrameRenderTarget> GetOutput(ViewportId) const override { return {}; }
        std::optional<GraphImageHandle> ResolveViewOutput(ViewOutputRef) const override { return {}; }
        std::optional<GraphImageHandle> ResolveImage(const RenderResourceKey &) const override { return {}; }
        std::variant<FrameError, ShaderHandle> CreateShader(const RenderTechniqueData &) override { return FrameError{FrameErrorCode::UNSUPPORTED}; }
        std::shared_ptr<const ShaderReflection> GetShaderReflection(ShaderHandle handle) const noexcept override
        {
            const auto it = shaders.find(handle);
            return it == shaders.end() ? nullptr : it->second.reflection;
        }
        std::shared_ptr<const ShaderParameterTable> GetShaderParameterTable(ShaderHandle handle) const noexcept override
        {
            const auto it = shaders.find(handle);
            return it == shaders.end() ? nullptr : it->second.parameters;
        }
        std::variant<FrameError, SamplerHandle> CreateSampler(const Sampler::Descriptor &) override { return FrameError{FrameErrorCode::UNSUPPORTED}; }
        std::variant<FrameError, RasterBufferRange> Upload(std::span<const std::byte>, BufferUsageFlags, uint64_t = 0) override { return FrameError{FrameErrorCode::UNSUPPORTED}; }
        std::variant<FrameError, RasterUniformBinding> WriteUniform(uint32_t, uint32_t, std::span<const std::byte>, ShaderResourceType) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED};
        }
        FrameBuildInputs                                                                         inputs;
        uint32_t                                                                                 nextShaderId = 1;
        std::unordered_map<ShaderHandle, ExternalShaderRecord, BackendHandleHash<ShaderHandleTag>> shaders;
    };
} // namespace

TEST(ExternalPass, IndependentLayoutsAndNamesLinkWithoutBuiltinPipeline)
{
    static_assert(!std::is_same_v<test_pipeline::first::ToonParams, test_pipeline::second::ToonParams>);
    EXPECT_EQ(sizeof(test_pipeline::first::ToonParams), 16u);
    EXPECT_EQ(sizeof(test_pipeline::second::ToonParams), 80u);
    ExternalPassServices services;
    for (const auto *schema : {&test_pipeline::first::GetToonPassReflection(), &test_pipeline::second::GetToonPassReflection()}) {
        RasterDraw draw;
        draw.shader = services.RegisterShader(*schema);
        PassResourceBindings bindings(*schema);
        for (const auto &block : schema->blocks) {
            ASSERT_TRUE(
                std::holds_alternative<FrameOperationComplete>(bindings.Uniform({block.set, block.binding}, {{1, block.set}, 0, block.size})));
        }
        const PassResourceBindings *groups[]{&bindings};
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(PassResourceBindings::Apply(services, draw, groups)));
        ASSERT_EQ(ResolveRasterBindings(draw).uniforms.size(), 3u);
        EXPECT_EQ(ResolveRasterBindings(draw).uniforms[1].binding, schema->blocks[1].binding);
    }
}
