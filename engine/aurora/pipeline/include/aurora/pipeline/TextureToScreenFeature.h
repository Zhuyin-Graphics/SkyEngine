#pragma once

#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/ISceneExtensionSnapshot.h>

namespace sky::aurora {
    struct TextureToScreenSnapshot final
        : SceneExtensionSnapshot<TextureToScreenSnapshot, MakeSceneExtensionTypeId("sky.aurora.TextureToScreenSnapshot")> {
        Vector4  tint{1.f, 1.f, 1.f, 1.f};
        uint64_t revision = 0;
    };

    std::shared_ptr<IFrameGraphFeature> CreateTextureToScreenFeature(Name name, RenderTechniqueData shader);
    FrameExtensionPayload               TextureToScreenInput(Name feature, ViewportId output, ViewOutputRef source, Vector4 tint = {1, 1, 1, 1});
    FrameExtensionPayload               TextureToScreenInput(Name feature, ViewportId output, RenderResourceKey source, Vector4 tint = {1, 1, 1, 1});
} // namespace sky::aurora
