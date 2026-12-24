//
// Created on 2026/12/17.
//

#include "WaterPayload.h"

#include <cmath>
#include <cstddef>
#include <cstring>
#include <type_traits>

namespace sky::water {
    namespace {
        struct WireHeader {
            uint32_t             version           = WaterPayload::VERSION;
            uint32_t             enabled           = 1;
            uint32_t             drawCount         = 0;
            uint32_t             hasSource         = 0;
            uint32_t             synchronizedClock = 0;
            WaterShadingSettings compositeShading;
            Vector3              wind{};
            double               wavePhaseSeconds = 0.0;
            WaterStamp           source;
        };

        struct WireDrawRecord {
            WaterRenderBodyDraw draw;
            uint32_t            flowResourceIndex = std::numeric_limits<uint32_t>::max();
            uint32_t            vertexCount       = 0;
            uint32_t            indexCount        = 0;
            uint64_t            customMeshKey     = 0;
        };

        static_assert(std::is_trivially_copyable_v<WireHeader>);
        static_assert(std::is_trivially_copyable_v<WireDrawRecord>);
        static_assert(std::is_trivially_copyable_v<WaterMeshVertex>);

        bool FiniteVec4(const Vector4 &v)
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w);
        }

        bool ValidBoolByte(const aurora::FrameExtensionPayload &payload, size_t offset)
        {
            const bool f = false;
            const bool t = true;
            return std::memcmp(payload.bytes.data() + offset, &f, sizeof(bool)) == 0 ||
                   std::memcmp(payload.bytes.data() + offset, &t, sizeof(bool)) == 0;
        }

        bool ValidateShadingBools(const aurora::FrameExtensionPayload &payload, size_t baseOffset)
        {
            const size_t offsets[] = {
                baseOffset + offsetof(WaterShadingSettings, reflection) + offsetof(WaterReflectionSettings, enabled),
                baseOffset + offsetof(WaterShadingSettings, refraction) + offsetof(WaterRefractionSettings, enabled),
                baseOffset + offsetof(WaterShadingSettings, foam) + offsetof(WaterFoamSettings, enabled),
            };
            for (const size_t off : offsets) {
                if (!ValidBoolByte(payload, off))
                    return false;
            }
            return true;
        }

        WaterRenderFrame ToRenderFrame(const WaterPayload &wire)
        {
            WaterRenderFrame frame;
            frame.enabled           = wire.enabled != 0u;
            frame.drawCount         = wire.drawCount;
            frame.draws             = wire.draws;
            frame.compositeShading  = wire.compositeShading;
            frame.wind              = wire.wind;
            frame.wavePhaseSeconds  = wire.wavePhaseSeconds;
            frame.synchronizedClock = wire.synchronizedClock != 0u;
            if (wire.hasSource != 0u)
                frame.source = wire.source;
            return frame;
        }
    } // namespace

    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeWaterFrame(const WaterRenderFrame &frame, aurora::ViewportId output)
    {
        return EncodeWaterFrame(frame, output, {});
    }

    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeWaterFrame(const WaterRenderFrame &frame, aurora::ViewportId output, std::span<const WaterEncodedDrawExtras> extras)
    {
        if (const auto error = ValidateWaterRenderFrame(frame))
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, error->message};
        if (!frame.enabled || !output.IsValid() || frame.drawCount == 0)
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Water output, enabled state, or draws are invalid"};
        if (!extras.empty() && extras.size() != frame.drawCount)
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Water draw extras count mismatch"};

        uint64_t totalBytes = sizeof(WireHeader) + static_cast<uint64_t>(frame.drawCount) * sizeof(WireDrawRecord);
        std::array<WireDrawRecord, WaterStateLimits::MAX_RENDER_WATER_BODIES> records{};

        for (uint32_t i = 0; i < frame.drawCount; ++i) {
            records[i].draw = frame.draws[i];
            for (uint32_t wi = records[i].draw.whirlpoolCount; wi < WaterStateLimits::MAX_OCEAN_WHIRLPOOLS; ++wi)
                records[i].draw.whirlpools[wi] = {};
            for (uint32_t bi = records[i].draw.breakingWaveCount; bi < WaterStateLimits::MAX_OCEAN_BREAKING_WAVES; ++bi)
                records[i].draw.breakingWaves[bi] = {};
            if (!extras.empty()) {
                records[i].flowResourceIndex = extras[i].flowResourceIndex;
                records[i].customMeshKey     = extras[i].customMeshKey;
                if (const WaterMeshPatch *mesh = extras[i].customMesh) {
                    if (mesh->vertices.empty() != mesh->indices.empty()) {
                        return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                     "Water custom mesh vertices and indices must both be empty or non-empty"};
                    }
                    if (!mesh->vertices.empty()) {
                        if ((mesh->indices.size() % 3u) != 0u ||
                            mesh->vertices.size() > std::numeric_limits<uint32_t>::max() ||
                            mesh->indices.size() > std::numeric_limits<uint32_t>::max()) {
                            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                         "Water custom mesh topology or size is invalid"};
                        }
                        for (const auto &v : mesh->vertices) {
                            if (!FiniteVec4(v.positionAndU) || !FiniteVec4(v.normalAndV)) {
                                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                             "Water custom mesh vertex contains non-finite values"};
                            }
                        }
                        const uint32_t vCount = static_cast<uint32_t>(mesh->vertices.size());
                        for (const uint32_t idx : mesh->indices) {
                            if (idx >= vCount) {
                                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                             "Water custom mesh index out of range"};
                            }
                        }
                        records[i].vertexCount = vCount;
                        records[i].indexCount  = static_cast<uint32_t>(mesh->indices.size());
                        const uint64_t vertBytes = static_cast<uint64_t>(records[i].vertexCount) * sizeof(WaterMeshVertex);
                        const uint64_t idxBytes  = static_cast<uint64_t>(records[i].indexCount) * sizeof(uint32_t);
                        if (vertBytes > WaterPayload::MAX_PAYLOAD_BYTES - totalBytes ||
                            idxBytes > WaterPayload::MAX_PAYLOAD_BYTES - totalBytes - vertBytes) {
                            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                                         "Water payload exceeds maximum size"};
                        }
                        totalBytes += vertBytes + idxBytes;
                    }
                }
            }
        }

        if (totalBytes > WaterPayload::MAX_PAYLOAD_BYTES)
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Water payload exceeds maximum size"};

        WireHeader header;
        header.version           = WaterPayload::VERSION;
        header.enabled           = frame.enabled ? 1u : 0u;
        header.drawCount         = frame.drawCount;
        header.hasSource         = frame.source ? 1u : 0u;
        header.synchronizedClock = frame.synchronizedClock ? 1u : 0u;
        header.compositeShading  = frame.compositeShading;
        header.wind              = frame.wind;
        header.wavePhaseSeconds  = frame.wavePhaseSeconds;
        if (frame.source)
            header.source = *frame.source;

        aurora::FrameExtensionPayload payload;
        payload.feature = Name("water.surface");
        payload.outputs = {output};
        payload.bytes.resize(static_cast<size_t>(totalBytes));

        size_t offset = 0;
        std::memcpy(payload.bytes.data() + offset, &header, sizeof(header));
        offset += sizeof(header);
        for (uint32_t i = 0; i < frame.drawCount; ++i) {
            std::memcpy(payload.bytes.data() + offset, &records[i], sizeof(WireDrawRecord));
            offset += sizeof(WireDrawRecord);
        }
        for (uint32_t i = 0; i < frame.drawCount; ++i) {
            if (records[i].vertexCount == 0u)
                continue;
            const WaterMeshPatch *mesh      = extras[i].customMesh;
            const size_t          vertBytes = static_cast<size_t>(records[i].vertexCount) * sizeof(WaterMeshVertex);
            const size_t          idxBytes  = static_cast<size_t>(records[i].indexCount) * sizeof(uint32_t);
            std::memcpy(payload.bytes.data() + offset, mesh->vertices.data(), vertBytes);
            offset += vertBytes;
            std::memcpy(payload.bytes.data() + offset, mesh->indices.data(), idxBytes);
            offset += idxBytes;
        }
        return payload;
    }

    std::variant<aurora::RendererError, WaterPayload> DecodeWaterPayload(const aurora::FrameExtensionPayload &payload)
    {
        if (payload.feature != Name("water.surface") || payload.outputs.size() != 1 || !payload.outputs.front().IsValid() ||
            payload.bytes.size() < sizeof(WireHeader) || payload.bytes.size() > WaterPayload::MAX_PAYLOAD_BYTES) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid water payload envelope"};
        }

        if (!ValidateShadingBools(payload, offsetof(WireHeader, compositeShading)))
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid composite shading bool in water payload"};

        WireHeader header;
        std::memcpy(&header, payload.bytes.data(), sizeof(header));
        if (header.version != WaterPayload::VERSION || header.enabled > 1u || header.hasSource > 1u || header.synchronizedClock > 1u ||
            header.drawCount == 0 || header.drawCount > WaterStateLimits::MAX_RENDER_WATER_BODIES ||
            (!header.hasSource &&
             (header.source.world || header.source.generation || header.source.revision || header.source.tick || header.source.clockRevision))) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid water payload header, drawCount, or source"};
        }

        uint64_t offset = sizeof(WireHeader);
        const uint64_t drawTableBytes = static_cast<uint64_t>(header.drawCount) * sizeof(WireDrawRecord);
        if (drawTableBytes > static_cast<uint64_t>(payload.bytes.size()) - offset)
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Truncated water draw table"};

        WaterPayload wire;
        wire.version           = header.version;
        wire.enabled           = header.enabled;
        wire.drawCount         = header.drawCount;
        wire.hasSource         = header.hasSource;
        wire.synchronizedClock = header.synchronizedClock;
        wire.compositeShading  = header.compositeShading;
        wire.wind              = header.wind;
        wire.wavePhaseSeconds  = header.wavePhaseSeconds;
        wire.source            = header.source;

        std::array<uint32_t, WaterStateLimits::MAX_RENDER_WATER_BODIES> vertexCounts{};
        std::array<uint32_t, WaterStateLimits::MAX_RENDER_WATER_BODIES> indexCounts{};

        for (uint32_t i = 0; i < header.drawCount; ++i) {
            const size_t drawOffset = static_cast<size_t>(offset + static_cast<uint64_t>(i) * sizeof(WireDrawRecord));
            const size_t baseDraw   = drawOffset + offsetof(WireDrawRecord, draw);
            if (!ValidBoolByte(payload, baseDraw + offsetof(WaterRenderBodyDraw, fft) + offsetof(OceanFftSettings, enabled)) ||
                !ValidBoolByte(payload, baseDraw + offsetof(WaterRenderBodyDraw, geometry) + offsetof(WaterGeometryRenderDesc, followCamera)) ||
                !ValidBoolByte(payload, baseDraw + offsetof(WaterRenderBodyDraw, geometry) + offsetof(WaterGeometryRenderDesc, doubleSided)) ||
                !ValidBoolByte(payload, baseDraw + offsetof(WaterRenderBodyDraw, syncable)) ||
                !ValidBoolByte(payload, baseDraw + offsetof(WaterRenderBodyDraw, hasTimeIntegration)) ||
                !ValidateShadingBools(payload, baseDraw + offsetof(WaterRenderBodyDraw, shading))) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid draw bool representation in water payload"};
            }

            WireDrawRecord rec;
            std::memcpy(&rec, payload.bytes.data() + drawOffset, sizeof(rec));
            if (rec.draw.whirlpoolCount > WaterStateLimits::MAX_OCEAN_WHIRLPOOLS ||
                rec.draw.breakingWaveCount > WaterStateLimits::MAX_OCEAN_BREAKING_WAVES) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid ocean anomaly count in water payload"};
            }
            for (uint32_t wi = 0; wi < WaterStateLimits::MAX_OCEAN_WHIRLPOOLS; ++wi) {
                const size_t wpOff = baseDraw + offsetof(WaterRenderBodyDraw, whirlpools) + wi * sizeof(OceanWhirlpoolFeature);
                if (!ValidBoolByte(payload, wpOff + offsetof(OceanWhirlpoolFeature, enabled)))
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid whirlpool bool in water payload"};
                if (static_cast<uint32_t>(rec.draw.whirlpools[wi].mode) >= static_cast<uint32_t>(WhirlpoolMode::END))
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid whirlpool mode in water payload"};
            }
            for (uint32_t wi = rec.draw.whirlpoolCount; wi < WaterStateLimits::MAX_OCEAN_WHIRLPOOLS; ++wi)
                rec.draw.whirlpools[wi] = {};
            for (uint32_t bi = 0; bi < WaterStateLimits::MAX_OCEAN_BREAKING_WAVES; ++bi) {
                const size_t bwOff = baseDraw + offsetof(WaterRenderBodyDraw, breakingWaves) + bi * sizeof(OceanBreakingWaveFeature);
                if (!ValidBoolByte(payload, bwOff + offsetof(OceanBreakingWaveFeature, enabled)) ||
                    !ValidBoolByte(payload, bwOff + offsetof(OceanBreakingWaveFeature, autoLoop)) ||
                    !ValidBoolByte(payload, bwOff + offsetof(OceanBreakingWaveFeature, emitImpactRipple))) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid breaking wave bool in water payload"};
                }
                if (static_cast<uint32_t>(rec.draw.breakingWaves[bi].mode) >= static_cast<uint32_t>(BreakingWaveMode::END))
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid breaking wave mode in water payload"};
            }
            for (uint32_t bi = rec.draw.breakingWaveCount; bi < WaterStateLimits::MAX_OCEAN_BREAKING_WAVES; ++bi)
                rec.draw.breakingWaves[bi] = {};
            if (rec.flowResourceIndex != std::numeric_limits<uint32_t>::max() &&
                rec.flowResourceIndex >= payload.resources.size()) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid water flow resource index"};
            }
            if ((rec.vertexCount == 0u) != (rec.indexCount == 0u) || (rec.indexCount % 3u) != 0u) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid water custom mesh counts"};
            }

            wire.draws[i]               = rec.draw;
            wire.flowResourceIndices[i] = rec.flowResourceIndex;
            wire.customMeshKeys[i]      = rec.customMeshKey;
            vertexCounts[i]             = rec.vertexCount;
            indexCounts[i]              = rec.indexCount;
        }
        offset += drawTableBytes;

        for (uint32_t i = 0; i < header.drawCount; ++i) {
            const uint32_t vCount = vertexCounts[i];
            const uint32_t iCount = indexCounts[i];
            if (vCount == 0u)
                continue;

            const uint64_t vertBytes = static_cast<uint64_t>(vCount) * sizeof(WaterMeshVertex);
            const uint64_t idxBytes  = static_cast<uint64_t>(iCount) * sizeof(uint32_t);
            const uint64_t remaining = static_cast<uint64_t>(payload.bytes.size()) - offset;
            if (vertBytes > remaining || idxBytes > remaining - vertBytes) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Truncated water custom mesh stream"};
            }

            auto &mesh = wire.customMeshes[i];
            mesh.vertices.resize(vCount);
            mesh.indices.resize(iCount);
            std::memcpy(mesh.vertices.data(), payload.bytes.data() + static_cast<size_t>(offset), static_cast<size_t>(vertBytes));
            offset += vertBytes;
            std::memcpy(mesh.indices.data(), payload.bytes.data() + static_cast<size_t>(offset), static_cast<size_t>(idxBytes));
            offset += idxBytes;

            for (const auto &v : mesh.vertices) {
                if (!FiniteVec4(v.positionAndU) || !FiniteVec4(v.normalAndV)) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET,
                                                 "Non-finite custom mesh vertex in water payload"};
                }
            }
            for (const uint32_t idx : mesh.indices) {
                if (idx >= vCount) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET,
                                                 "Custom mesh index out of bounds in water payload"};
                }
            }
        }

        if (offset != payload.bytes.size()) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Trailing bytes in water payload"};
        }

        if (const auto error = ValidateWaterRenderFrame(ToRenderFrame(wire)))
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, error->message};
        return wire;
    }

    std::variant<aurora::RendererError, WaterPayloadGeometrySummary>
    InspectWaterPayloadGeometry(const aurora::FrameExtensionPayload &payload)
    {
        if (payload.feature != Name("water.surface") || payload.outputs.size() != 1 || !payload.outputs.front().IsValid() ||
            payload.bytes.size() < sizeof(WireHeader) || payload.bytes.size() > WaterPayload::MAX_PAYLOAD_BYTES) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid water payload envelope"};
        }
        WireHeader header;
        std::memcpy(&header, payload.bytes.data(), sizeof(header));
        if (header.version != WaterPayload::VERSION || header.enabled > 1u || header.hasSource > 1u ||
            header.synchronizedClock > 1u || header.drawCount == 0 ||
            header.drawCount > WaterStateLimits::MAX_RENDER_WATER_BODIES ||
            (!header.hasSource &&
             (header.source.world || header.source.generation || header.source.revision || header.source.tick || header.source.clockRevision))) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid water payload header"};
        }
        const uint64_t drawTableBytes = static_cast<uint64_t>(header.drawCount) * sizeof(WireDrawRecord);
        if (drawTableBytes > static_cast<uint64_t>(payload.bytes.size()) - sizeof(WireHeader)) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Truncated water draw table"};
        }

        WaterPayloadGeometrySummary summary;
        summary.enabled   = header.enabled != 0u;
        summary.drawCount = header.drawCount;
        for (uint32_t i = 0; i < header.drawCount; ++i) {
            const size_t drawOffset = sizeof(WireHeader) + static_cast<size_t>(i) * sizeof(WireDrawRecord);
            const size_t baseDraw   = drawOffset + offsetof(WireDrawRecord, draw);
            if (!ValidBoolByte(payload, baseDraw + offsetof(WaterRenderBodyDraw, geometry) + offsetof(WaterGeometryRenderDesc, followCamera)) ||
                !ValidBoolByte(payload, baseDraw + offsetof(WaterRenderBodyDraw, geometry) + offsetof(WaterGeometryRenderDesc, doubleSided))) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid geometry bool in water payload"};
            }
            WireDrawRecord rec;
            std::memcpy(&rec, payload.bytes.data() + drawOffset, sizeof(rec));
            const auto &g = rec.draw.geometry;
            if (static_cast<uint32_t>(g.type) >= static_cast<uint32_t>(WaterGeometryType::END) ||
                !std::isfinite(g.centerOffset.x) || !std::isfinite(g.centerOffset.y) || !std::isfinite(g.centerOffset.z) ||
                !std::isfinite(g.extentX) || !std::isfinite(g.extentZ) || !std::isfinite(g.elevation)) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid geometry descriptor in water payload"};
            }
            summary.entries[i] = WaterPayloadGeometryEntry{
                .customMeshKey       = rec.customMeshKey,
                .hasInlineCustomMesh = rec.vertexCount > 0u,
                .type                = g.type,
                .subdivX             = g.subdivX,
                .subdivZ             = g.subdivZ,
                .followCamera        = g.followCamera,
                .centerOffset        = g.centerOffset,
                .extentX             = g.extentX,
                .extentZ             = g.extentZ,
                .elevation           = g.elevation,
            };
        }
        return summary;
    }

    std::variant<aurora::RendererError, WaterRenderFrame> DecodeWaterRenderFrame(const aurora::FrameExtensionPayload &payload)
    {
        auto decoded = DecodeWaterPayload(payload);
        if (const auto *error = std::get_if<aurora::RendererError>(&decoded))
            return *error;
        return ToRenderFrame(std::get<WaterPayload>(decoded));
    }
} // namespace sky::water
