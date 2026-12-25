//
// Created on 2026/10/17.
//
#include <editor/render/UiSnapshotProducer.h>

#include <algorithm>
#include <cmath>

namespace sky::editor {
    using namespace aurora;

    namespace {
        DecodedTextureData BuildUiDecodedTexture(const ui::UIImageData &image)
        {
            DecodedTextureData decoded;
            decoded.desc.imageType   = ImageType::IMAGE_2D;
            decoded.desc.format      = PixelFormat::RGBA8_UNORM;
            decoded.desc.extent      = {image.width, image.height, 1u};
            decoded.desc.mipLevels   = 1u;
            decoded.desc.arrayLayers = 1u;
            decoded.desc.samples     = SampleCount::X1;
            decoded.desc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
            decoded.desc.memory      = MemoryType::GPU_ONLY;
            DecodedImageMip mip;
            mip.mipLevel   = 0u;
            mip.arrayLayer = 0u;
            mip.extent     = {image.width, image.height, 1u};
            mip.rowPitch   = image.width * 4u;
            mip.bytes      = image.pixels;
            decoded.mips.push_back(std::move(mip));
            return decoded;
        }
    } // namespace

    UiSnapshotProducer::UiSnapshotProducer(uint64_t deviceEpoch, std::shared_ptr<aurora::RenderResourceHost> resourceHost)
        : epoch(deviceEpoch), host(std::move(resourceHost))
    {
        ui::UIImageData white{1, 1, {255, 255, 255, 255}};
        textures.emplace(0, Texture{{Uuid::Create(), 1, 0, epoch}, 0, 0, std::move(white)});
        cpuBytes = 4;
    }
    std::optional<RendererError> UiSnapshotProducer::Validate(const ui::UIImageData &image, uint64_t previous) const
    {
        if (!image.width || !image.height || image.width > 16384 || image.height > 16384 ||
            uint64_t(image.width) * image.height * 4 != image.pixels.size())
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Invalid complete UI RGBA8 image"};
        if (image.pixels.size() > 64ull * 1024 * 1024 - (cpuBytes - previous))
            return RendererError{RendererErrorCode::OUT_OF_MEMORY, "UI CPU image budget exceeded"};
        return {};
    }
    ui::UITextureId UiSnapshotProducer::RegisterTexture(const ui::UIImageData &image)
    {
        while (nextId != UINT32_MAX && (textures.contains(nextId) || views.contains(nextId)))
            ++nextId;
        if (nextId == UINT32_MAX) {
            failure = RendererError{RendererErrorCode::OUT_OF_MEMORY, "UI texture IDs exhausted"};
            return 0;
        }
        return RegisterTextureAs(nextId++, image);
    }
    ui::UITextureId UiSnapshotProducer::RegisterTextureAs(ui::UITextureId id, const ui::UIImageData &image)
    {
        if (id < 2 || views.contains(id))
            return 0;
        if (textures.contains(id))
            return id;
        if (textures.size() >= 1024) {
            failure = RendererError{RendererErrorCode::OUT_OF_MEMORY, "UI texture count budget exceeded"};
            return 0;
        }
        if (auto error = Validate(image)) {
            failure = std::move(error);
            return 0;
        }
        textures.emplace(id, Texture{{Uuid::Create(), 1, 0, epoch}, 0, 0, image});
        cpuBytes += image.pixels.size();
        failure.reset();
        return id;
    }
    void UiSnapshotProducer::UpdateTexture(ui::UITextureId id, const ui::UIImageData &image)
    {
        const auto found = textures.find(id);
        if (id < 2 || found == textures.end())
            return;
        if (auto error = Validate(image, found->second.image.pixels.size())) {
            failure = std::move(error);
            return;
        }
        auto &texture = found->second;
        if (texture.key.revision == UINT64_MAX) {
            failure = RendererError{RendererErrorCode::OUT_OF_MEMORY, "UI texture revisions exhausted"};
            return;
        }
        cpuBytes -= texture.image.pixels.size();
        texture.image = image;
        cpuBytes += texture.image.pixels.size();
        // Same-size updates stream in-place via UpdateSubRegion without changing the published revision.
        if (!texture.proxy.IsValid() || texture.publishedWidth != image.width || texture.publishedHeight != image.height) {
            ++texture.key.revision;
        }
        texture.dirty = true;
        failure.reset();
    }
    void UiSnapshotProducer::ReleaseTexture(ui::UITextureId id)
    {
        const auto found = textures.find(id);
        if (id < 2 || found == textures.end())
            return;
        cpuBytes -= found->second.image.pixels.size();
        textures.erase(found);
    }
    ui::UITextureId UiSnapshotProducer::RegisterView(ViewOutputRef view)
    {
        while (nextId != UINT32_MAX && (textures.contains(nextId) || views.contains(nextId)))
            ++nextId;
        if (nextId == UINT32_MAX || views.size() >= 64)
            return 0;
        const auto id = nextId++;
        views.emplace(id, view);
        return id;
    }
    bool UiSnapshotProducer::UpdateView(ui::UITextureId id, ViewOutputRef view)
    {
        const auto found = views.find(id);
        if (found == views.end())
            return false;
        found->second = view;
        return true;
    }
    void UiSnapshotProducer::ReleaseView(ui::UITextureId id)
    {
        views.erase(id);
    }
    void UiSnapshotProducer::Flush(FramePacket &)
    {
        if (!host || host->IsClosed()) {
            return;
        }
        for (auto &[id, texture] : textures) {
            if (!texture.dirty)
                continue;
            if (texture.proxy.IsValid() && texture.publishedWidth == texture.image.width && texture.publishedHeight == texture.image.height) {
                TextureSubRegionUpdate update;
                update.offset     = {0, 0, 0};
                update.extent     = {texture.image.width, texture.image.height, 1u};
                update.mipLevel   = 0u;
                update.arrayLayer = 0u;
                update.rowPitch   = texture.image.width * 4u;
                update.pixels     = std::make_shared<const std::vector<uint8_t>>(texture.image.pixels);
                if (std::holds_alternative<FrameError>(texture.proxy.UpdateSubRegion(update))) {
                    continue;
                }
            } else if (texture.proxy.IsValid()) {
                if (std::holds_alternative<FrameError>(host->HotReloadTexture(texture.proxy, BuildUiDecodedTexture(texture.image), texture.key.revision))) {
                    continue;
                }
                texture.publishedWidth  = texture.image.width;
                texture.publishedHeight = texture.image.height;
            } else {
                texture.proxy =
                    host->CreateTextureWithMetadata(BuildUiDecodedTexture(texture.image), texture.key.product, texture.key.revision, 0u, epoch);
                if (!texture.proxy.IsValid()) {
                    continue;
                }
                texture.publishedWidth  = texture.image.width;
                texture.publishedHeight = texture.image.height;
            }
            texture.dirty = false;
        }
    }
    std::variant<RendererError, FrameExtensionPayload>
    UiSnapshotProducer::Snapshot(Name feature, ViewportId output, Extent2D extent, const ui::UIDrawData &data, ViewOutputRef content) const
    {
        if (failure) {
            auto err = std::move(*failure);
            failure.reset();
            return err;
        }
        if (!extent.width || !extent.height)
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "UI snapshot requires a nonempty extent"};
        RenderUiSnapshot snapshot;
        snapshot.output  = output;
        snapshot.indices = data.indices;
        snapshot.vertices.reserve(data.vertices.size());
        for (const auto &source : data.vertices) {
            RenderUiVertex vertex;
            vertex.x = source.x / extent.width;
            vertex.y = source.y / extent.height;
            vertex.u = source.u;
            vertex.v = source.v;
            for (uint32_t channel = 0; channel < 4; ++channel)
                vertex.color[channel] = float((source.color >> (channel * 8)) & 255) / 255;
            vertex.shape  = {source.u - source.roundCenterX, source.v - source.roundCenterY, source.roundHalfX, source.roundHalfY};
            vertex.radius = source.roundRadius;
            snapshot.vertices.push_back(vertex);
        }
        for (const auto &source : data.commands) {
            if (!source.indexCount)
                continue;
            if (!std::isfinite(source.clip.left) || !std::isfinite(source.clip.top) || !std::isfinite(source.clip.right) ||
                !std::isfinite(source.clip.bottom))
                continue;
            const float left   = std::clamp(source.clip.left / extent.width, 0.f, 1.f);
            const float top    = std::clamp(source.clip.top / extent.height, 0.f, 1.f);
            const float right  = std::clamp(source.clip.right / extent.width, 0.f, 1.f);
            const float bottom = std::clamp(source.clip.bottom / extent.height, 0.f, 1.f);
            if (left >= right || top >= bottom)
                continue;
            RenderUiDraw draw;
            draw.firstIndex = source.indexOffset;
            draw.indexCount = source.indexCount;
            draw.clip       = {left, top, right, bottom};
            if (source.textureId == 1 && !source.shape)
                draw.texture = content;
            else if (const auto viewBinding = views.find(source.textureId); !source.shape && viewBinding != views.end())
                draw.texture = viewBinding->second;
            else {
                const auto found = textures.find(source.shape ? 0 : source.textureId);
                if (found == textures.end())
                    continue;
                draw.image = found->second.key;
            }
            snapshot.draws.push_back(draw);
        }
        return EncodeRenderUiSnapshot(feature, std::move(snapshot));
    }
} // namespace sky::editor
