#pragma once

#include <aurora/renderer/RenderResourceProxies.h>

#include <cstring>
#include <memory>

namespace sky::aurora {

    // Extracts LOD0 float3 POSITION and uint32 indices from a validated MeshGeometryData for CPU picking/GI.
    inline std::shared_ptr<const CpuPickableGeometry> ExtractCpuPickableGeometry(const MeshGeometryData &geo)
    {
        if (!geo.IsValid() || geo.lods.empty()) {
            return {};
        }
        const RasterVertexAttribute *posAttr = nullptr;
        for (const auto &attr : geo.attributes) {
            if (attr.semantic == "POSITION" && attr.semanticIndex == 0u && attr.format == Format::F_RGB32) {
                posAttr = &attr;
                break;
            }
        }
        if (!posAttr || posAttr->offset + sizeof(Vector3) > geo.vertexStride) {
            return {};
        }
        auto out    = std::make_shared<CpuPickableGeometry>();
        out->bounds = geo.bounds;
        out->positions.resize(geo.vertexCount);
        for (uint32_t v = 0; v < geo.vertexCount; ++v) {
            std::memcpy(&out->positions[v], geo.vertexBytes.data() + static_cast<size_t>(v) * geo.vertexStride + posAttr->offset, sizeof(Vector3));
        }
        const auto &lod0 = geo.lods.front();
        out->indices.resize(lod0.indexCount);
        if (lod0.indexType == IndexType::U16) {
            for (uint32_t i = 0; i < lod0.indexCount; ++i) {
                uint16_t raw = 0;
                std::memcpy(&raw, geo.indexBytes.data() + lod0.indexOffset + static_cast<size_t>(i) * sizeof(uint16_t), sizeof(uint16_t));
                out->indices[i] = raw;
            }
        } else {
            std::memcpy(out->indices.data(), geo.indexBytes.data() + lod0.indexOffset, static_cast<size_t>(lod0.indexCount) * sizeof(uint32_t));
        }
        out->subMeshes.reserve(lod0.subMeshes.size());
        for (const auto &sm : lod0.subMeshes) {
            out->subMeshes.push_back(CpuSubMeshRange{sm.firstIndex, sm.indexCount, sm.vertexOffset, sm.materialSlot});
        }
        return out;
    }

} // namespace sky::aurora
