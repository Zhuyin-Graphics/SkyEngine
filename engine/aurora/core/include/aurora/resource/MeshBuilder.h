#pragma once

#include <array>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/renderer/RenderRasterData.h>
#include <aurora/rhi/VertexSemantic.h>
#include <core/math/GeometryGenerator.h>
#include <core/math/Vector2.h>
#include <core/math/Vector3.h>
#include <core/math/Vector4.h>
#include <core/shapes/AABB.h>
#include <cstdint>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace sky::aurora {

    struct MeshSubMeshRange {
        uint32_t firstIndex   = 0;
        uint32_t indexCount   = 0;
        uint32_t vertexOffset = 0;
        uint32_t materialSlot = 0;

        bool operator==(const MeshSubMeshRange &) const = default;
    };

    struct MeshLodDesc {
        uint32_t                      indexOffset         = 0;
        uint32_t                      indexCount          = 0;
        IndexType                     indexType           = IndexType::U32;
        float                         screenSizeThreshold = 0.f;
        std::vector<MeshSubMeshRange> subMeshes;

        bool operator==(const MeshLodDesc &) const = default;
    };

    struct MeshGeometryData {
        uint32_t                           vertexCount  = 0;
        uint32_t                           vertexStride = 0;
        VertexSemanticMask                 semanticMask;
        std::vector<RasterVertexAttribute> attributes;
        std::vector<uint8_t>               vertexBytes;
        std::vector<uint8_t>               indexBytes;
        IndexType                          indexType = IndexType::U32;
        std::vector<MeshLodDesc>           lods;
        AABB                               bounds;

        bool           IsValid() const noexcept;
        RenderMeshData ToRenderMeshData() const;
    };

    class MeshBuilder final {
    public:
        MeshBuilder &SetPositions(std::span<const Vector3> values);
        MeshBuilder &SetNormals(std::span<const Vector3> values);
        MeshBuilder &SetTangents(std::span<const Vector4> values);
        MeshBuilder &SetUV0(std::span<const Vector2> values);
        MeshBuilder &SetUV1(std::span<const Vector2> values);
        MeshBuilder &SetUV2(std::span<const Vector2> values);
        MeshBuilder &SetUV3(std::span<const Vector2> values);
        MeshBuilder &SetColors(std::span<const Vector4> values);
        MeshBuilder &SetSkinWeights(std::span<const std::array<uint8_t, 4>> joints, std::span<const Vector4> weights);
        MeshBuilder &SetIndices(std::span<const uint32_t> values);
        MeshBuilder &SetIndices(std::span<const uint16_t> values);
        MeshBuilder &AddSubMesh(uint32_t firstIndex, uint32_t indexCount, uint32_t vertexOffset = 0, uint32_t materialSlot = 0);
        MeshBuilder &AddLod(std::span<const uint32_t> indices, float screenSizeThreshold, std::span<const MeshSubMeshRange> subMeshes = {});

        std::variant<FrameError, MeshGeometryData>        Build() const noexcept;
        static std::variant<FrameError, MeshGeometryData> FromStreams(const sky::GeometryStreams &streams) noexcept;

    private:
        struct PendingLod {
            std::vector<uint32_t>         indices;
            float                         screenSizeThreshold = 0.f;
            std::vector<MeshSubMeshRange> subMeshes;
        };

        std::vector<Vector3>                             positions;
        std::optional<std::vector<Vector3>>              normals;
        std::optional<std::vector<Vector4>>              tangents;
        std::array<std::optional<std::vector<Vector2>>, 4> uvs;
        std::optional<std::vector<Vector4>>              colors;
        std::optional<std::vector<std::array<uint8_t, 4>>> joints;
        std::optional<std::vector<Vector4>>              weights;
        std::vector<uint32_t>                            indices;
        std::vector<MeshSubMeshRange>                    subMeshes;
        std::vector<PendingLod>                          extraLods;
    };

} // namespace sky::aurora
