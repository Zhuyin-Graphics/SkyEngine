#pragma once

#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/rhi/PipelineState.h>

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

namespace sky::aurora {

    namespace detail {
        constexpr uint64_t kPipelineKeyFnvOffset = 14695981039346656037ull;
        constexpr uint64_t kPipelineKeyFnvPrime  = 1099511628211ull;

        constexpr uint64_t Fnv1aByte(uint64_t h, uint8_t b) noexcept
        {
            return (h ^ uint64_t(b)) * kPipelineKeyFnvPrime;
        }

        constexpr uint64_t Fnv1aU64(uint64_t h, uint64_t v) noexcept
        {
            for (uint32_t i = 0; i < 8; ++i)
                h = Fnv1aByte(h, static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
            return h;
        }

        constexpr uint64_t HashSemanticPrimary(std::string_view text) noexcept
        {
            uint64_t h = kPipelineKeyFnvOffset;
            for (char c : text)
                h = Fnv1aByte(h, static_cast<uint8_t>(c));
            return h;
        }

        constexpr uint64_t HashSemanticSecondary(std::string_view text) noexcept
        {
            uint64_t h = 0x9e3779b97f4a7c15ull;
            for (char c : text) {
                h ^= uint64_t(static_cast<uint8_t>(c)) + 0x9e3779b97f4a7c15ull + (h << 6u) + (h >> 2u);
            }
            return h;
        }
    } // namespace detail

    struct PackedBlendState {
        uint64_t bits = 0;

        static constexpr PackedBlendState Pack(const BlendState &b) noexcept
        {
            return {(uint64_t(b.blendEn ? 1u : 0u) << 0u) | (uint64_t(static_cast<uint8_t>(b.srcColor)) << 1u) |
                    (uint64_t(static_cast<uint8_t>(b.dstColor)) << 9u) | (uint64_t(static_cast<uint8_t>(b.colorBlendOp)) << 17u) |
                    (uint64_t(static_cast<uint8_t>(b.srcAlpha)) << 25u) | (uint64_t(static_cast<uint8_t>(b.dstAlpha)) << 33u) |
                    (uint64_t(static_cast<uint8_t>(b.alphaBlendOp)) << 41u) | (uint64_t(b.writeMask) << 49u)};
        }

        bool operator==(const PackedBlendState &) const = default;
    };

    struct PackedVertexBinding {
        uint32_t stride = 0;
        uint8_t  rate   = 0;
        uint8_t  pad[3]{};

        bool operator==(const PackedVertexBinding &) const = default;
    };

    struct PackedVertexAttribute {
        uint64_t semanticHash1 = 0;
        uint64_t semanticHash2 = 0;
        uint32_t offset        = 0;
        uint16_t semanticIndex = 0;
        uint8_t  location      = 0;
        uint8_t  binding       = 0;
        uint8_t  format        = 0;
        uint8_t  semanticLen   = 0;
        uint8_t  pad[6]{};

        bool operator==(const PackedVertexAttribute &) const = default;
    };

    // Zero-heap fixed-capacity POD pipeline lookup key with precomputed 64-bit FNV-1a hash.
    struct GraphicsPipelineKey {
        static constexpr uint32_t MAX_COLORS     = MAX_COLOR_ATTACHMENTS;
        static constexpr uint32_t MAX_BINDINGS   = MAX_VERTEX_BINDINGS;
        static constexpr uint32_t MAX_ATTRIBUTES = 16;

        uint64_t                                          epoch                = 0;
        uint64_t                                          scope                = 0;
        ShaderHandle                                      shader;
        uint32_t                                          subpass              = 0;
        uint32_t                                          viewMask            = 0;
        uint32_t                                          cullMode            = 0;
        uint8_t                                           numColors           = 0;
        uint8_t                                           depthStencil        = 0;
        uint8_t                                           sampleCount         = 0;
        uint8_t                                           depthFlags          = 0;
        uint8_t                                           vertexBindingCount  = 0;
        uint8_t                                           vertexAttributeCount = 0;
        uint8_t                                           bindingModelFlags   = 0;
        std::array<uint8_t, MAX_COLORS>                   colorFormats{};
        std::array<PackedBlendState, MAX_COLORS>          blendStates{};
        std::array<PackedVertexBinding, MAX_BINDINGS>     vertexBindings{};
        std::array<PackedVertexAttribute, MAX_ATTRIBUTES> vertexAttributes{};
        uint64_t                                          hash                = 0;

        static bool TryBuild(const RasterDraw             &source,
                             const AttachmentFormat       &format,
                             uint64_t                      epoch,
                             uint64_t                      scope,
                             uint32_t                      subpass,
                             GraphicsPipelineKey          &out,
                             bool                          useDescriptorHeap = false,
                             std::span<const BlendState>   resolvedBlends    = {}) noexcept
        {
            if (format.numColors > MAX_COLORS || source.vertices.size() > MAX_BINDINGS || source.attributes.size() > MAX_ATTRIBUTES)
                return false;

            out                      = {};
            out.epoch                = epoch;
            out.scope                = scope;
            out.shader               = source.shader;
            out.subpass              = subpass;
            out.viewMask             = format.viewMask;
            out.cullMode             = source.cullMode.value;
            out.numColors            = static_cast<uint8_t>(format.numColors);
            out.depthStencil         = static_cast<uint8_t>(format.depthStencil);
            out.sampleCount          = static_cast<uint8_t>(format.sampleCount);
            out.depthFlags           = static_cast<uint8_t>((source.depth.test ? 1u : 0u) | (source.depth.write ? 2u : 0u) |
                                                            (static_cast<uint8_t>(source.depth.compare) << 2u));
            out.vertexBindingCount   = static_cast<uint8_t>(source.vertices.size());
            out.vertexAttributeCount = static_cast<uint8_t>(source.attributes.size());
            out.bindingModelFlags    = useDescriptorHeap ? 1u : 0u;

            uint64_t h = detail::kPipelineKeyFnvOffset;
            h          = detail::Fnv1aU64(h, out.epoch);
            h          = detail::Fnv1aU64(h, out.scope);
            h          = detail::Fnv1aU64(h, (uint64_t(out.shader.generation) << 32u) | out.shader.index);
            h          = detail::Fnv1aU64(h, out.shader.epoch);
            h          = detail::Fnv1aU64(h, (uint64_t(out.subpass) << 32u) | out.viewMask);
            h          = detail::Fnv1aU64(h, (uint64_t(out.cullMode) << 32u) | (uint64_t(out.numColors) << 24u) |
                                                (uint64_t(out.depthStencil) << 16u) | (uint64_t(out.sampleCount) << 8u) |
                                                uint64_t(out.depthFlags));
            h          = detail::Fnv1aByte(h, out.bindingModelFlags);

            for (uint32_t i = 0; i < out.numColors; ++i) {
                out.colorFormats[i] = static_cast<uint8_t>(format.colors[i]);
                const BlendState &blend =
                    i < resolvedBlends.size() ? resolvedBlends[i] : ResolveDrawBlendState(source, i);
                out.blendStates[i] = PackedBlendState::Pack(blend);
                h                  = detail::Fnv1aByte(h, out.colorFormats[i]);
                h                  = detail::Fnv1aU64(h, out.blendStates[i].bits);
            }

            h = detail::Fnv1aByte(h, out.vertexBindingCount);
            for (uint32_t i = 0; i < out.vertexBindingCount; ++i) {
                out.vertexBindings[i].stride = source.vertices[i].stride;
                out.vertexBindings[i].rate   = static_cast<uint8_t>(source.vertices[i].rate);
                h                            = detail::Fnv1aU64(h, (uint64_t(out.vertexBindings[i].stride) << 8u) | out.vertexBindings[i].rate);
            }

            h = detail::Fnv1aByte(h, out.vertexAttributeCount);
            for (uint32_t i = 0; i < out.vertexAttributeCount; ++i) {
                const auto &attr                = source.attributes[i];
                auto       &packed              = out.vertexAttributes[i];
                packed.semanticHash1            = detail::HashSemanticPrimary(attr.semantic);
                packed.semanticHash2            = detail::HashSemanticSecondary(attr.semantic);
                packed.offset                   = attr.offset;
                packed.semanticIndex            = static_cast<uint16_t>(attr.semanticIndex);
                packed.location                 = static_cast<uint8_t>(attr.location);
                packed.binding                  = static_cast<uint8_t>(attr.binding);
                packed.format                   = static_cast<uint8_t>(attr.format);
                packed.semanticLen              = static_cast<uint8_t>(attr.semantic.size());
                h                               = detail::Fnv1aU64(h, packed.semanticHash1);
                h                               = detail::Fnv1aU64(h, packed.semanticHash2);
                h                               = detail::Fnv1aU64(h, (uint64_t(packed.offset) << 32u) | (uint64_t(packed.semanticIndex) << 16u) |
                                                                          (uint64_t(packed.location) << 8u) | packed.binding);
                h                               = detail::Fnv1aU64(h, (uint64_t(packed.format) << 8u) | packed.semanticLen);
            }

            out.hash = h;
            return true;
        }

        bool operator==(const GraphicsPipelineKey &other) const noexcept
        {
            if (hash != other.hash || epoch != other.epoch || scope != other.scope || shader != other.shader ||
                subpass != other.subpass || viewMask != other.viewMask || cullMode != other.cullMode || numColors != other.numColors ||
                depthStencil != other.depthStencil || sampleCount != other.sampleCount || depthFlags != other.depthFlags ||
                vertexBindingCount != other.vertexBindingCount || vertexAttributeCount != other.vertexAttributeCount ||
                bindingModelFlags != other.bindingModelFlags)
                return false;
            for (uint32_t i = 0; i < numColors; ++i)
                if (colorFormats[i] != other.colorFormats[i] || blendStates[i] != other.blendStates[i])
                    return false;
            for (uint32_t i = 0; i < vertexBindingCount; ++i)
                if (vertexBindings[i] != other.vertexBindings[i])
                    return false;
            for (uint32_t i = 0; i < vertexAttributeCount; ++i)
                if (vertexAttributes[i] != other.vertexAttributes[i])
                    return false;
            return true;
        }
    };

    struct GraphicsPipelineKeyHash {
        size_t operator()(const GraphicsPipelineKey &key) const noexcept
        {
            return static_cast<size_t>(key.hash);
        }
    };

} // namespace sky::aurora
