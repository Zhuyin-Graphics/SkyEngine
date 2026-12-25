#include <aurora/resource/MeshBuilder.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace sky::aurora {
    namespace {

        constexpr uint32_t AlignUp4(uint32_t value) noexcept
        {
            return (value + 3u) & ~3u;
        }

        constexpr uint32_t AttributeFormatSize(Format format) noexcept
        {
            switch (format) {
            case Format::F_R32:
            case Format::U_RGBA8:
                return 4u;
            case Format::F_RG32:
                return 8u;
            case Format::F_RGB32:
                return 12u;
            case Format::F_RGBA32:
                return 16u;
            default:
                return 0u;
            }
        }

        bool IsFiniteVec2(const Vector2 &v) noexcept
        {
            return std::isfinite(v.x) && std::isfinite(v.y);
        }

        bool IsFiniteVec3(const Vector3 &v) noexcept
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
        }

        bool IsFiniteVec4(const Vector4 &v) noexcept
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w);
        }

        bool IsValidBounds(const AABB &box) noexcept
        {
            return IsFiniteVec3(box.min) && IsFiniteVec3(box.max) &&
                   box.min.x <= box.max.x && box.min.y <= box.max.y && box.min.z <= box.max.z;
        }

        FrameError InvalidMesh(const char *message) noexcept
        {
            return FrameError{.code = FrameErrorCode::INVALID_ARGUMENT, .message = message};
        }

        std::optional<FrameError> ValidateLodIndicesAndSubMeshes(std::span<const uint32_t>         lodIndices,
                                                                 std::span<const MeshSubMeshRange> lodSubMeshes,
                                                                 uint32_t                          vertexCount) noexcept
        {
            if (lodIndices.empty()) {
                return InvalidMesh("Mesh LOD indices must not be empty");
            }
            for (uint32_t idx : lodIndices) {
                if (idx >= vertexCount) {
                    return InvalidMesh("Mesh index exceeds vertexCount");
                }
            }
            for (const auto &sm : lodSubMeshes) {
                if (sm.indexCount == 0u) {
                    return InvalidMesh("Mesh submesh indexCount must be nonzero");
                }
                if (sm.firstIndex > lodIndices.size() || sm.indexCount > lodIndices.size() - sm.firstIndex) {
                    return InvalidMesh("Mesh submesh index range exceeds LOD index count");
                }
                if (sm.vertexOffset >= vertexCount || sm.vertexOffset > static_cast<uint32_t>(std::numeric_limits<int32_t>::max())) {
                    return InvalidMesh("Mesh submesh vertexOffset exceeds vertexCount");
                }
                if (sm.vertexOffset > 0u) {
                    const uint32_t end = sm.firstIndex + sm.indexCount;
                    for (uint32_t i = sm.firstIndex; i < end; ++i) {
                        if (static_cast<uint64_t>(lodIndices[i]) + sm.vertexOffset >= vertexCount) {
                            return InvalidMesh("Mesh submesh index plus vertexOffset exceeds vertexCount");
                        }
                    }
                }
            }
            return std::nullopt;
        }

    } // namespace

    bool MeshGeometryData::IsValid() const noexcept
    {
        if (vertexCount == 0u || vertexStride == 0u || (vertexStride % 4u) != 0u) {
            return false;
        }
        if (static_cast<uint64_t>(vertexCount) * vertexStride != vertexBytes.size()) {
            return false;
        }
        if (attributes.empty() || !semanticMask.Test(VertexSemantic::POSITION)) {
            return false;
        }
        for (const auto &attr : attributes) {
            const uint32_t attrSize = AttributeFormatSize(attr.format);
            if (attr.binding != 0u || attrSize == 0u || (attr.offset % 4u) != 0u || attr.offset > vertexStride ||
                attrSize > vertexStride - attr.offset) {
                return false;
            }
        }
        if (indexType != IndexType::U16 && indexType != IndexType::U32) {
            return false;
        }
        if (lods.empty() || indexBytes.empty() || !IsValidBounds(bounds)) {
            return false;
        }
        float prevThreshold = 0.f;
        for (size_t i = 0; i < lods.size(); ++i) {
            const auto &lod = lods[i];
            if (lod.indexCount == 0u || (lod.indexType != IndexType::U16 && lod.indexType != IndexType::U32) || (lod.indexOffset % 4u) != 0u) {
                return false;
            }
            const uint64_t elemSize = (lod.indexType == IndexType::U16) ? 2ull : 4ull;
            const uint64_t byteSpan = static_cast<uint64_t>(lod.indexCount) * elemSize;
            if (lod.indexOffset > indexBytes.size() || byteSpan > indexBytes.size() - lod.indexOffset) {
                return false;
            }
            if (!std::isfinite(lod.screenSizeThreshold) || lod.screenSizeThreshold < 0.f) {
                return false;
            }
            if (i == 0u) {
                if (lod.screenSizeThreshold > 1.f) {
                    return false;
                }
            } else if (lod.screenSizeThreshold >= prevThreshold) {
                return false;
            }
            prevThreshold = lod.screenSizeThreshold;
            if (lod.subMeshes.empty()) {
                return false;
            }
            for (const auto &sm : lod.subMeshes) {
                if (sm.indexCount == 0u || sm.firstIndex > lod.indexCount || sm.indexCount > lod.indexCount - sm.firstIndex ||
                    sm.vertexOffset >= vertexCount) {
                    return false;
                }
            }
        }
        return true;
    }

    RenderMeshData MeshGeometryData::ToRenderMeshData() const
    {
        RenderMeshData out;
        if (!IsValid()) {
            return out;
        }
        out.streams.push_back(RenderMeshStream{
            .offset = 0u,
            .size   = vertexBytes.size(),
            .stride = vertexStride,
            .rate   = VertexInputRate::PER_VERTEX,
        });
        out.attributes = attributes;
        out.lods.reserve(lods.size());
        for (const auto &lod : lods) {
            const uint64_t elemSize = (lod.indexType == IndexType::U16) ? 2ull : 4ull;
            RenderMeshLod  renderLod{
                 .offset  = lod.indexOffset,
                 .size    = static_cast<uint64_t>(lod.indexCount) * elemSize,
                 .type    = lod.indexType,
                 .command = CmdDrawIndexed{.indexCount = lod.indexCount, .instanceCount = 1u, .firstIndex = 0u, .vertexOffset = 0, .firstInstance = 0u},
            };
            renderLod.sections.reserve(lod.subMeshes.size());
            for (const auto &sm : lod.subMeshes) {
                renderLod.sections.push_back(CmdDrawIndexed{
                    .indexCount    = sm.indexCount,
                    .instanceCount = 1u,
                    .firstIndex    = sm.firstIndex,
                    .vertexOffset  = static_cast<int32_t>(sm.vertexOffset),
                    .firstInstance = 0u,
                });
            }
            out.lods.push_back(std::move(renderLod));
        }
        return out;
    }

    MeshBuilder &MeshBuilder::SetPositions(std::span<const Vector3> values)
    {
        positions.assign(values.begin(), values.end());
        return *this;
    }

    MeshBuilder &MeshBuilder::SetNormals(std::span<const Vector3> values)
    {
        normals.emplace(values.begin(), values.end());
        return *this;
    }

    MeshBuilder &MeshBuilder::SetTangents(std::span<const Vector4> values)
    {
        tangents.emplace(values.begin(), values.end());
        return *this;
    }

    MeshBuilder &MeshBuilder::SetUV0(std::span<const Vector2> values)
    {
        uvs[0].emplace(values.begin(), values.end());
        return *this;
    }

    MeshBuilder &MeshBuilder::SetUV1(std::span<const Vector2> values)
    {
        uvs[1].emplace(values.begin(), values.end());
        return *this;
    }

    MeshBuilder &MeshBuilder::SetUV2(std::span<const Vector2> values)
    {
        uvs[2].emplace(values.begin(), values.end());
        return *this;
    }

    MeshBuilder &MeshBuilder::SetUV3(std::span<const Vector2> values)
    {
        uvs[3].emplace(values.begin(), values.end());
        return *this;
    }

    MeshBuilder &MeshBuilder::SetColors(std::span<const Vector4> values)
    {
        colors.emplace(values.begin(), values.end());
        return *this;
    }

    MeshBuilder &MeshBuilder::SetSkinWeights(std::span<const std::array<uint8_t, 4>> jointsIn, std::span<const Vector4> weightsIn)
    {
        joints.emplace(jointsIn.begin(), jointsIn.end());
        weights.emplace(weightsIn.begin(), weightsIn.end());
        return *this;
    }

    MeshBuilder &MeshBuilder::SetIndices(std::span<const uint32_t> values)
    {
        indices.assign(values.begin(), values.end());
        return *this;
    }

    MeshBuilder &MeshBuilder::SetIndices(std::span<const uint16_t> values)
    {
        indices.resize(values.size());
        for (size_t i = 0; i < values.size(); ++i) {
            indices[i] = values[i];
        }
        return *this;
    }

    MeshBuilder &MeshBuilder::AddSubMesh(uint32_t firstIndex, uint32_t indexCount, uint32_t vertexOffset, uint32_t materialSlot)
    {
        subMeshes.push_back(MeshSubMeshRange{
            .firstIndex   = firstIndex,
            .indexCount   = indexCount,
            .vertexOffset = vertexOffset,
            .materialSlot = materialSlot,
        });
        return *this;
    }

    MeshBuilder &MeshBuilder::AddLod(std::span<const uint32_t> lodIndices, float screenSizeThreshold, std::span<const MeshSubMeshRange> lodSubMeshes)
    {
        PendingLod pending;
        pending.indices.assign(lodIndices.begin(), lodIndices.end());
        pending.screenSizeThreshold = screenSizeThreshold;
        pending.subMeshes.assign(lodSubMeshes.begin(), lodSubMeshes.end());
        extraLods.push_back(std::move(pending));
        return *this;
    }

    std::variant<FrameError, MeshGeometryData> MeshBuilder::Build() const noexcept
    {
        if (positions.empty()) {
            return InvalidMesh("Mesh positions must not be empty");
        }
        if (positions.size() > std::numeric_limits<uint32_t>::max()) {
            return InvalidMesh("Mesh vertex count exceeds uint32_t range");
        }
        const auto vertexCount = static_cast<uint32_t>(positions.size());

        AABB bounds(positions[0], positions[0]);
        for (const auto &p : positions) {
            if (!IsFiniteVec3(p)) {
                return InvalidMesh("Mesh position contains non-finite value");
            }
            bounds.min.x = std::min(bounds.min.x, p.x);
            bounds.min.y = std::min(bounds.min.y, p.y);
            bounds.min.z = std::min(bounds.min.z, p.z);
            bounds.max.x = std::max(bounds.max.x, p.x);
            bounds.max.y = std::max(bounds.max.y, p.y);
            bounds.max.z = std::max(bounds.max.z, p.z);
        }

        if (normals) {
            if (normals->size() != vertexCount) {
                return InvalidMesh("Mesh normal count does not match position count");
            }
            for (const auto &n : *normals) {
                if (!IsFiniteVec3(n)) {
                    return InvalidMesh("Mesh normal contains non-finite value");
                }
            }
        }
        if (tangents) {
            if (tangents->size() != vertexCount) {
                return InvalidMesh("Mesh tangent count does not match position count");
            }
            for (const auto &t : *tangents) {
                if (!IsFiniteVec4(t)) {
                    return InvalidMesh("Mesh tangent contains non-finite value");
                }
            }
        }
        for (uint32_t uvIdx = 0; uvIdx < 4u; ++uvIdx) {
            if (uvs[uvIdx]) {
                if (uvs[uvIdx]->size() != vertexCount) {
                    return InvalidMesh("Mesh UV count does not match position count");
                }
                for (const auto &uv : *uvs[uvIdx]) {
                    if (!IsFiniteVec2(uv)) {
                        return InvalidMesh("Mesh UV contains non-finite value");
                    }
                }
            }
        }
        if (colors) {
            if (colors->size() != vertexCount) {
                return InvalidMesh("Mesh color count does not match position count");
            }
            for (const auto &c : *colors) {
                if (!IsFiniteVec4(c)) {
                    return InvalidMesh("Mesh color contains non-finite value");
                }
            }
        }
        if (joints.has_value() != weights.has_value()) {
            return InvalidMesh("Mesh skinning requires both joints and weights");
        }
        if (joints && weights) {
            if (joints->size() != vertexCount || weights->size() != vertexCount) {
                return InvalidMesh("Mesh skinning attribute count does not match position count");
            }
            for (const auto &w : *weights) {
                if (!IsFiniteVec4(w)) {
                    return InvalidMesh("Mesh skin weight contains non-finite value");
                }
            }
        }

        std::vector<MeshSubMeshRange> lod0SubMeshes = subMeshes;
        if (lod0SubMeshes.empty() && !indices.empty()) {
            lod0SubMeshes.push_back(MeshSubMeshRange{
                .firstIndex   = 0u,
                .indexCount   = static_cast<uint32_t>(indices.size()),
                .vertexOffset = 0u,
                .materialSlot = 0u,
            });
        }
        if (const auto err = ValidateLodIndicesAndSubMeshes(indices, lod0SubMeshes, vertexCount)) {
            return *err;
        }

        float prevThreshold = 1.0f;
        for (const auto &extra : extraLods) {
            if (!std::isfinite(extra.screenSizeThreshold) || extra.screenSizeThreshold < 0.f || extra.screenSizeThreshold >= prevThreshold) {
                return InvalidMesh("Mesh LOD screenSizeThreshold must be finite and strictly descending in [0, prevThreshold)");
            }
            prevThreshold = extra.screenSizeThreshold;

            std::vector<MeshSubMeshRange> extraSubMeshes = extra.subMeshes;
            if (extraSubMeshes.empty() && !extra.indices.empty()) {
                extraSubMeshes.push_back(MeshSubMeshRange{
                    .firstIndex   = 0u,
                    .indexCount   = static_cast<uint32_t>(extra.indices.size()),
                    .vertexOffset = 0u,
                    .materialSlot = 0u,
                });
            }
            if (const auto err = ValidateLodIndicesAndSubMeshes(extra.indices, extraSubMeshes, vertexCount)) {
                return *err;
            }
        }

        MeshGeometryData out;
        out.vertexCount = vertexCount;
        out.bounds      = bounds;

        uint32_t offset      = 0u;
        uint32_t posOffset   = 0u;
        uint32_t normOffset  = 0u;
        uint32_t tangOffset  = 0u;
        std::array<uint32_t, 4> uvOffsets{};
        uint32_t colorOffset = 0u;
        uint32_t jointOffset = 0u;
        uint32_t weightOffset = 0u;

        const auto addAttribute = [&](VertexSemantic semantic, Format format, const char *name, uint32_t semanticIndex, uint32_t size) -> uint32_t {
            offset = AlignUp4(offset);
            out.semanticMask.Set(semantic);
            out.attributes.push_back(RasterVertexAttribute{
                .location      = static_cast<uint32_t>(out.attributes.size()),
                .binding       = 0u,
                .offset        = offset,
                .format        = format,
                .semantic      = name,
                .semanticIndex = semanticIndex,
            });
            const uint32_t attrOffset = offset;
            offset += size;
            return attrOffset;
        };

        posOffset = addAttribute(VertexSemantic::POSITION, Format::F_RGB32, "POSITION", 0u, sizeof(Vector3));
        if (normals) {
            normOffset = addAttribute(VertexSemantic::NORMAL, Format::F_RGB32, "NORMAL", 0u, sizeof(Vector3));
        }
        if (tangents) {
            tangOffset = addAttribute(VertexSemantic::TANGENT, Format::F_RGBA32, "TANGENT", 0u, sizeof(Vector4));
        }
        constexpr std::array<VertexSemantic, 4> uvSemantics = {
            VertexSemantic::UV1, VertexSemantic::UV2, VertexSemantic::UV3, VertexSemantic::UV4
        };
        for (uint32_t uvIdx = 0; uvIdx < 4u; ++uvIdx) {
            if (uvs[uvIdx]) {
                uvOffsets[uvIdx] = addAttribute(uvSemantics[uvIdx], Format::F_RG32, "TEXCOORD", uvIdx, sizeof(Vector2));
            }
        }
        if (colors) {
            colorOffset = addAttribute(VertexSemantic::COLOR, Format::F_RGBA32, "COLOR", 0u, sizeof(Vector4));
        }
        if (joints && weights) {
            jointOffset  = addAttribute(VertexSemantic::JOINTS, Format::U_RGBA8, "JOINTS", 0u, 4u);
            weightOffset = addAttribute(VertexSemantic::WEIGHTS, Format::F_RGBA32, "WEIGHTS", 0u, sizeof(Vector4));
        }

        out.vertexStride = AlignUp4(offset);
        out.vertexBytes.assign(static_cast<size_t>(vertexCount) * out.vertexStride, 0u);
        for (uint32_t v = 0; v < vertexCount; ++v) {
            uint8_t *dst = out.vertexBytes.data() + static_cast<size_t>(v) * out.vertexStride;
            std::memcpy(dst + posOffset, &positions[v], sizeof(Vector3));
            if (normals) {
                std::memcpy(dst + normOffset, &(*normals)[v], sizeof(Vector3));
            }
            if (tangents) {
                std::memcpy(dst + tangOffset, &(*tangents)[v], sizeof(Vector4));
            }
            for (uint32_t uvIdx = 0; uvIdx < 4u; ++uvIdx) {
                if (uvs[uvIdx]) {
                    std::memcpy(dst + uvOffsets[uvIdx], &(*uvs[uvIdx])[v], sizeof(Vector2));
                }
            }
            if (colors) {
                std::memcpy(dst + colorOffset, &(*colors)[v], sizeof(Vector4));
            }
            if (joints && weights) {
                std::memcpy(dst + jointOffset, (*joints)[v].data(), 4u);
                std::memcpy(dst + weightOffset, &(*weights)[v], sizeof(Vector4));
            }
        }

        bool useU16 = vertexCount <= 65535u;
        if (useU16) {
            for (uint32_t idx : indices) {
                if (idx > 65535u) {
                    useU16 = false;
                    break;
                }
            }
        }
        if (useU16) {
            for (const auto &extra : extraLods) {
                for (uint32_t idx : extra.indices) {
                    if (idx > 65535u) {
                        useU16 = false;
                        break;
                    }
                }
                if (!useU16) {
                    break;
                }
            }
        }
        out.indexType = useU16 ? IndexType::U16 : IndexType::U32;

        const auto appendLodBytes = [&](std::span<const uint32_t> lodIndices, float threshold, std::vector<MeshSubMeshRange> lodSubMeshes) {
            const uint32_t alignedOffset = AlignUp4(static_cast<uint32_t>(out.indexBytes.size()));
            out.indexBytes.resize(alignedOffset, 0u);

            const size_t elemSize  = useU16 ? sizeof(uint16_t) : sizeof(uint32_t);
            const size_t byteCount = lodIndices.size() * elemSize;
            const size_t writePos  = out.indexBytes.size();
            out.indexBytes.resize(writePos + byteCount, 0u);
            if (useU16) {
                for (size_t i = 0; i < lodIndices.size(); ++i) {
                    const auto val = static_cast<uint16_t>(lodIndices[i]);
                    std::memcpy(out.indexBytes.data() + writePos + i * sizeof(uint16_t), &val, sizeof(uint16_t));
                }
            } else {
                std::memcpy(out.indexBytes.data() + writePos, lodIndices.data(), byteCount);
            }
            out.indexBytes.resize(AlignUp4(static_cast<uint32_t>(out.indexBytes.size())), 0u);

            out.lods.push_back(MeshLodDesc{
                .indexOffset         = alignedOffset,
                .indexCount          = static_cast<uint32_t>(lodIndices.size()),
                .indexType           = out.indexType,
                .screenSizeThreshold = threshold,
                .subMeshes           = std::move(lodSubMeshes),
            });
        };

        out.lods.reserve(1u + extraLods.size());
        appendLodBytes(indices, 1.0f, std::move(lod0SubMeshes));
        for (const auto &extra : extraLods) {
            std::vector<MeshSubMeshRange> extraSubMeshes = extra.subMeshes;
            if (extraSubMeshes.empty()) {
                extraSubMeshes.push_back(MeshSubMeshRange{
                    .firstIndex   = 0u,
                    .indexCount   = static_cast<uint32_t>(extra.indices.size()),
                    .vertexOffset = 0u,
                    .materialSlot = 0u,
                });
            }
            appendLodBytes(extra.indices, extra.screenSizeThreshold, std::move(extraSubMeshes));
        }

        return out;
    }

    std::variant<FrameError, MeshGeometryData> MeshBuilder::FromStreams(const sky::GeometryStreams &streams) noexcept
    {
        MeshBuilder builder;
        builder.SetPositions(streams.positions);
        if (!streams.normals.empty()) {
            builder.SetNormals(streams.normals);
        }
        if (!streams.tangents.empty()) {
            builder.SetTangents(streams.tangents);
        }
        if (!streams.uvs.empty()) {
            builder.SetUV0(streams.uvs);
        }
        builder.SetIndices(streams.indices);
        return builder.Build();
    }

} // namespace sky::aurora
