//
// Editor UI FrameGraph feature (owns UI snapshot codec, shader, and raster pass).
//

#pragma once

#include <array>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/ISceneExtensionSnapshot.h>
#include <string_view>

namespace sky::editor {
    struct RenderUiVertex {
        float                x = 0, y = 0, u = 0, v = 0;
        std::array<float, 4> color{1, 1, 1, 1};
        std::array<float, 4> shape{};
        float                radius = 0;
    };
    struct RenderUiDraw {
        aurora::ViewOutputRef texture;
        uint32_t              firstIndex = 0, indexCount = 0;
        // Top-left normalized clipping; coordinates are transformed using the actual output.
        std::array<float, 4>      clip{0, 0, 1, 1};
        aurora::RenderResourceKey image;
    };

    inline constexpr aurora::SceneExtensionTypeId kRenderUiSnapshotTypeId = aurora::MakeSceneExtensionTypeId("sky.editor.RenderUiSnapshot");

    struct RenderUiSnapshot final : aurora::SceneExtensionSnapshot<RenderUiSnapshot, kRenderUiSnapshotTypeId> {
        aurora::ViewportId          output;
        std::vector<RenderUiVertex> vertices;
        std::vector<uint32_t>       indices;
        std::vector<RenderUiDraw>   draws;
    };

    std::variant<aurora::RendererError, aurora::FrameExtensionPayload> EncodeRenderUiSnapshot(Name, const RenderUiSnapshot &);
    std::variant<aurora::RendererError, aurora::FrameExtensionPayload> EncodeRenderUiSnapshot(Name, RenderUiSnapshot &&);
    std::string_view                                                   RenderUiShaderSource();
    // Compile the supplied source on the producer; the feature creates native objects on the coordinator.
    std::variant<aurora::RendererError, std::shared_ptr<aurora::IFrameGraphFeature>> CreateUiRenderFeature(Name, aurora::RenderTechniqueData);
} // namespace sky::editor
