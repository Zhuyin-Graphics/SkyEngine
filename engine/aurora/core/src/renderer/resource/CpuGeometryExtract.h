#pragma once

#include <aurora/renderer/RenderResourceProxies.h>

#include <cmath>
#include <cstring>
#include <memory>

namespace sky::aurora {

    // Extracts LOD0 float3 POSITION, optional NORMAL/UV0, and uint32 indices from validated MeshGeometryData.
    inline std::shared_ptr<const CpuPickableGeometry> ExtractCpuPickableGeometry(const MeshGeometryData &geo)
    {
        if (!geo.IsValid() || geo.lods.empty()) {
            return {};
        }
        const RasterVertexAttribute *posAttr    = nullptr;
        const RasterVertexAttribute *normalAttr = nullptr;
        const RasterVertexAttribute *uvAttr     = nullptr;
        for (const auto &attr : geo.attributes) {
            if (!posAttr && attr.semantic == "POSITION" && attr.semanticIndex == 0u && attr.format == Format::F_RGB32) {
                posAttr = &attr;
            } else if (!normalAttr && attr.semantic == "NORMAL" && attr.semanticIndex == 0u && attr.format == Format::F_RGB32) {
                normalAttr = &attr;
            } else if (!uvAttr && (attr.semantic == "TEXCOORD" || attr.semantic == "UV1") && attr.semanticIndex == 0u &&
                       attr.format == Format::F_RG32) {
                uvAttr = &attr;
            }
        }
        if (!posAttr || static_cast<size_t>(posAttr->offset) + sizeof(Vector3) > geo.vertexStride) {
            return {};
        }
        auto out    = std::make_shared<CpuPickableGeometry>();
        out->bounds = geo.bounds;
        out->positions.resize(geo.vertexCount);
        for (uint32_t v = 0; v < geo.vertexCount; ++v) {
            std::memcpy(&out->positions[v], geo.vertexBytes.data() + static_cast<size_t>(v) * geo.vertexStride + posAttr->offset, sizeof(Vector3));
        }
        if (normalAttr && static_cast<size_t>(normalAttr->offset) + sizeof(Vector3) <= geo.vertexStride) {
            out->normals.resize(geo.vertexCount);
            bool allFinite = true;
            for (uint32_t v = 0; v < geo.vertexCount; ++v) {
                Vector3 n{};
                std::memcpy(&n, geo.vertexBytes.data() + static_cast<size_t>(v) * geo.vertexStride + normalAttr->offset, sizeof(Vector3));
                if (!std::isfinite(n.x) || !std::isfinite(n.y) || !std::isfinite(n.z)) {
                    allFinite = false;
                    break;
                }
                out->normals[v] = n;
            }
            if (!allFinite) {
                out->normals.clear();
            }
        }
        if (uvAttr && static_cast<size_t>(uvAttr->offset) + sizeof(Vector2) <= geo.vertexStride) {
            out->uvs.resize(geo.vertexCount);
            bool allFinite = true;
            for (uint32_t v = 0; v < geo.vertexCount; ++v) {
                Vector2 uv{};
                std::memcpy(&uv, geo.vertexBytes.data() + static_cast<size_t>(v) * geo.vertexStride + uvAttr->offset, sizeof(Vector2));
                if (!std::isfinite(uv.x) || !std::isfinite(uv.y)) {
                    allFinite = false;
                    break;
                }
                out->uvs[v] = uv;
            }
            if (!allFinite) {
                out->uvs.clear();
            }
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
