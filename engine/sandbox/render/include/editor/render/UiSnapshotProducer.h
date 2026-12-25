//
// Created on 2026/10/17.
//
#pragma once

#include <aurora/renderer/RenderResourceHost.h>
#include <editor/render/UiRenderFeature.h>
#include <map>
#include <memory>
#include <optional>
#include <ui/IUITextureRegistry.h>
#include <variant>
#include <vector>

namespace sky::editor {
    class UiSnapshotProducer final : public ui::IUITextureRegistry {
    public:
        explicit UiSnapshotProducer(uint64_t deviceEpoch, std::shared_ptr<aurora::RenderResourceHost> host = {});
        ui::UITextureId RegisterTexture(const ui::UIImageData &) override;
        ui::UITextureId RegisterTextureAs(ui::UITextureId, const ui::UIImageData &) override;
        void            UpdateTexture(ui::UITextureId, const ui::UIImageData &) override;
        void            ReleaseTexture(ui::UITextureId) override;
        ui::UITextureId RegisterView(aurora::ViewOutputRef);
        bool            UpdateView(ui::UITextureId, aurora::ViewOutputRef);
        void            ReleaseView(ui::UITextureId);
        std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
                 Snapshot(Name, aurora::ViewportId, aurora::Extent2D, const ui::UIDrawData &, aurora::ViewOutputRef) const;
        void     Flush(aurora::FramePacket &);
        uint64_t CpuBytes() const
        {
            return cpuBytes;
        }

    private:
        struct Texture {
            aurora::RenderResourceKey key;
            uint32_t                  publishedWidth  = 0;
            uint32_t                  publishedHeight = 0;
            ui::UIImageData           image;
            aurora::RenderTexture     proxy;
            bool                      dirty = true;
        };
        std::optional<aurora::RendererError>             Validate(const ui::UIImageData &, uint64_t previous = 0) const;
        uint64_t                                         epoch = 0, cpuBytes = 0;
        std::shared_ptr<aurora::RenderResourceHost>      host;
        ui::UITextureId                                  nextId = 2;
        mutable std::optional<aurora::RendererError>     failure;
        std::map<ui::UITextureId, Texture>               textures;
        std::map<ui::UITextureId, aurora::ViewOutputRef> views;
    };
} // namespace sky::editor
