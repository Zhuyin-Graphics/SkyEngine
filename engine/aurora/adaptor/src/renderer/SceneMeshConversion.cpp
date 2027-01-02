#include <aurora/adaptor/renderer/AssetResourceFeeder.h>

#include "AssetResourceFeederImpl.h"

#include <aurora/rhi/VertexSemantic.h>
#include <framework/asset/AssetBulkCodec.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <set>

namespace sky::aurora {

    namespace {

        bool ReadIndicesToU32(const std::vector<uint8_t> &bytes, IndexType type, uint32_t count, std::vector<uint32_t> &out)
        {
            out.resize(count);
            if (type == IndexType::U16) {
                if (bytes.size() != static_cast<size_t>(count) * sizeof(uint16_t)) {
                    return false;
                }
                for (uint32_t i = 0; i < count; ++i) {
                    uint16_t v = 0;
                    std::memcpy(&v, bytes.data() + static_cast<size_t>(i) * sizeof(uint16_t), sizeof(v));
                    out[i] = v;
                }
                return true;
            }
            if (bytes.size() != static_cast<size_t>(count) * sizeof(uint32_t)) {
                return false;
            }
            std::memcpy(out.data(), bytes.data(), bytes.size());
            return true;
        }

        uint32_t FormatByteSize(Format format)
        {
            switch (format) {
            case Format::F_R32:
            case Format::U_RGBA8: return 4u;
            case Format::F_RG32: return 8u;
            case Format::F_RGB32: return 12u;
            case Format::F_RGBA32: return 16u;
            default: return 0u;
            }
        }

        bool CanUseMeshBuilder(const MeshAssetData &data)
        {
            bool hasJoints  = false;
            bool hasWeights = false;
            for (const auto &attr : data.attributes) {
                if (attr.semanticIndex != 0u) {
                    return false;
                }
                const auto semantic = static_cast<VertexSemantic>(attr.semantic);
                const auto format   = static_cast<Format>(attr.format);
                switch (semantic) {
                case VertexSemantic::POSITION:
                case VertexSemantic::NORMAL:
                    if (format != Format::F_RGB32) {
                        return false;
                    }
                    break;
                case VertexSemantic::TANGENT:
                case VertexSemantic::COLOR:
                    if (format != Format::F_RGBA32) {
                        return false;
                    }
                    break;
                case VertexSemantic::UV1:
                case VertexSemantic::UV2:
                case VertexSemantic::UV3:
                case VertexSemantic::UV4:
                    if (format != Format::F_RG32) {
                        return false;
                    }
                    break;
                case VertexSemantic::JOINTS:
                    if (format != Format::U_RGBA8) {
                        return false;
                    }
                    hasJoints = true;
                    break;
                case VertexSemantic::WEIGHTS:
                    if (format != Format::F_RGBA32) {
                        return false;
                    }
                    hasWeights = true;
                    break;
                default: return false;
                }
            }
            return hasJoints == hasWeights;
        }

        // Converts extra LOD distances into strictly descending positive thresholds matching LodGroup::CalculateScreenSize at 90 deg FOV.
        std::vector<float> ComputeExtraLodThresholds(const AABB &bounds, const std::vector<MeshLodData> &extraLods)
        {
            const Vector3      halfExt = (bounds.max - bounds.min) * 0.5f;
            const float        radius  = std::max(0.01f, std::sqrt(halfExt.x * halfExt.x + halfExt.y * halfExt.y + halfExt.z * halfExt.z));
            std::vector<float> thresholds;
            thresholds.reserve(extraLods.size());
            constexpr float kMinPositiveFloor = 1e-5f;
            const float     stepFloor =
                extraLods.empty() ? kMinPositiveFloor : std::min(kMinPositiveFloor, 0.5f / static_cast<float>(extraLods.size() + 1u));
            float prev = 1.0f;
            for (size_t i = 0; i < extraLods.size(); ++i) {
                const float minFloor  = stepFloor * static_cast<float>(extraLods.size() - i);
                float       threshold = radius / std::max(1.0f, extraLods[i].distance);
                if (!std::isfinite(threshold) || threshold >= prev) {
                    threshold = (prev > minFloor) ? (prev * 0.99f) : std::nextafter(prev, 0.0f);
                }
                threshold = std::max(minFloor, threshold);
                if (threshold >= prev) {
                    const float nextDown = std::nextafter(prev, 0.0f);
                    threshold            = (nextDown > 0.0f) ? nextDown : (prev * 0.5f);
                }
                thresholds.push_back(threshold);
                prev = threshold;
            }
            return thresholds;
        }

    } // namespace

    namespace detail {

        bool ComputeSceneMeshBulkSpan(
            const Asset<Mesh> &asset, RendererInfo info, bool &outNeedsBulk, uint64_t &outOffset, uint64_t &outSize, RendererError &outError)
        {
            (void)info;
            outNeedsBulk     = false;
            outOffset        = 0;
            outSize          = 0;
            const auto &data = asset.Data();
            if (data.HasSkinInputs()) {
                const auto status = data.Validate();
                if (!status) {
                    outError = InvalidSceneAsset(status.message);
                    return false;
                }
            }
            const auto     indexType = static_cast<IndexType>(data.indexType);
            const uint32_t indexSize = indexType == IndexType::U16 ? 2u : 4u;
            if (!asset.GetUuid() || data.version != MeshAssetData::CURRENT_VERSION || (data.vertexCount == 0u) || (data.vertexStride == 0u) ||
                (data.indexCount == 0u) || data.vertexSize > MAX_SCENE_MESH_BYTES || data.indexSize > MAX_SCENE_MESH_BYTES ||
                data.vertexSize + data.indexSize > MAX_SCENE_MESH_BYTES || data.vertexSize != uint64_t(data.vertexCount) * data.vertexStride ||
                (indexType != IndexType::U16 && indexType != IndexType::U32) || data.indexSize != uint64_t(data.indexCount) * indexSize ||
                data.attributes.empty() || data.attributes.size() > 16 || data.subMeshes.size() > 8192) {
                outError = InvalidSceneAsset("Static scene mesh has invalid ranges");
                return false;
            }
            if (data.extraLods.size() > MeshAssetData::MAX_EXTRA_LODS) {
                outError = InvalidSceneAsset("Scene mesh extra LOD count exceeds maximum");
                return false;
            }

            uint64_t   minOffset = std::numeric_limits<uint64_t>::max();
            uint64_t   maxEnd    = 0;
            const auto addRange  = [&](uint64_t offset, uint64_t size) -> bool {
                if (size == 0) {
                    return true;
                }
                if (!BulkSliceFits(offset, size, std::numeric_limits<uint64_t>::max())) {
                    outError = InvalidSceneAsset("Scene mesh bulk slice overflows offset range");
                    return false;
                }
                minOffset = std::min(minOffset, offset);
                maxEnd    = std::max(maxEnd, offset + size);
                return true;
            };
            if (data.vertexData.empty() && !addRange(data.vertexOffset, data.vertexSize)) {
                return false;
            }
            if (data.indexData.empty() && !addRange(data.indexOffset, data.indexSize)) {
                return false;
            }
            float prevDistance = 0.f;
            for (size_t lodIdx = 0; lodIdx < data.extraLods.size(); ++lodIdx) {
                const auto &extra = data.extraLods[lodIdx];
                if (!std::isfinite(extra.distance) || extra.distance <= prevDistance || (extra.indexCount == 0u) ||
                    extra.indexSize != uint64_t(extra.indexCount) * indexSize || extra.subMeshes.size() != data.subMeshes.size()) {
                    outError = InvalidSceneAsset("Scene mesh extra LOD has invalid ranges");
                    return false;
                }
                prevDistance         = extra.distance;
                const bool hasInline = lodIdx < data.extraLodIndexData.size() && !data.extraLodIndexData[lodIdx].empty();
                if (!hasInline && !addRange(extra.indexOffset, extra.indexSize)) {
                    return false;
                }
            }
            if (minOffset < maxEnd) {
                const uint64_t span = maxEnd - minOffset;
                if (span > MAX_SCENE_MESH_BYTES * (2ull + data.extraLods.size())) {
                    outError = InvalidSceneAsset("Scene mesh bulk span exceeds budget");
                    return false;
                }
                outNeedsBulk = true;
                outOffset    = minOffset;
                outSize      = span;
            }
            return true;
        }

        std::variant<RendererError, MeshGeometryData> ConvertSceneMeshGeometryWithBulk(const Asset<Mesh>       &asset,
                                                                                       RendererInfo             info,
                                                                                       std::span<const uint8_t> bulkBytes,
                                                                                       uint64_t                 bulkBaseOffset,
                                                                                       std::vector<float>      *outLodDistances)
        {
            bool          needsBulk = false;
            uint64_t      spanOff   = 0;
            uint64_t      spanSize  = 0;
            RendererError error;
            if (!ComputeSceneMeshBulkSpan(asset, info, needsBulk, spanOff, spanSize, error)) {
                return error;
            }
            const auto &data          = asset.Data();
            const auto  indexType     = static_cast<IndexType>(data.indexType);
            const auto  sliceFromBulk = [&](uint64_t offset, uint64_t size, std::vector<uint8_t> &out) -> bool {
                if (size == 0) {
                    out.clear();
                    return true;
                }
                std::span<const uint8_t> sub;
                if (!SliceRelativeBulk(bulkBytes, bulkBaseOffset, offset, size, sub)) {
                    return false;
                }
                out.assign(sub.begin(), sub.end());
                return true;
            };

            std::vector<uint8_t> vertices;
            std::vector<uint8_t> indices;
            if (data.vertexData.empty()) {
                if (!sliceFromBulk(data.vertexOffset, data.vertexSize, vertices)) {
                    return InvalidSceneAsset("Scene mesh bulk read is incomplete");
                }
            } else {
                vertices = data.vertexData;
            }
            if (data.indexData.empty()) {
                if (!sliceFromBulk(data.indexOffset, data.indexSize, indices)) {
                    return InvalidSceneAsset("Scene mesh bulk read is incomplete");
                }
            } else {
                indices = data.indexData;
            }
            if (vertices.size() != data.vertexSize || indices.size() != data.indexSize) {
                return InvalidSceneAsset("Scene mesh bulk read is incomplete");
            }

            RenderResourceMetadata metaCheck;
            metaCheck.bounds = data.bounds.ToAABB();
            if (!IsValidRenderResourceMetadata(metaCheck)) {
                return detail::InvalidSceneAsset("Scene mesh bounds are invalid");
            }

            std::set<std::pair<uint8_t, uint8_t>> semantics;
            bool                                  hasPosition = false;
            std::vector<RasterVertexAttribute>    validatedAttributes;
            VertexSemanticMask                    validatedMask;
            uint32_t                              positionOffset = 0u;
            for (const auto &attribute : data.attributes) {
                const auto     format = static_cast<Format>(attribute.format);
                const uint32_t size   = FormatByteSize(format);
                if (size == 0u) {
                    return RendererError{.code = RendererErrorCode::UNSUPPORTED, .message = "Scene mesh vertex format is unsupported"};
                }
                if (attribute.semantic >= kVertexSemanticCount || !BulkSliceFits(attribute.offset, size, data.vertexStride) ||
                    !semantics.emplace(attribute.semantic, attribute.semanticIndex).second) {
                    return detail::InvalidSceneAsset("Scene mesh vertex attributes are invalid");
                }
                const auto  semantic            = static_cast<VertexSemantic>(attribute.semantic);
                const char *shaderSemantic      = VertexSemanticName(semantic);
                uint32_t    shaderSemanticIndex = attribute.semanticIndex;
                bool        isUvChannel         = true;
                switch (semantic) {
                case VertexSemantic::UV1: shaderSemanticIndex = 0; break;
                case VertexSemantic::UV2: shaderSemanticIndex = 1; break;
                case VertexSemantic::UV3: shaderSemanticIndex = 2; break;
                case VertexSemantic::UV4: shaderSemanticIndex = 3; break;
                default: isUvChannel = false; break;
                }
                if (isUvChannel) {
                    if (attribute.semanticIndex != 0) {
                        return detail::InvalidSceneAsset("UV channel semantics require semantic index zero");
                    }
                    shaderSemantic = "TEXCOORD";
                }
                if (semantic == VertexSemantic::POSITION && attribute.semanticIndex == 0 && format == Format::F_RGB32) {
                    hasPosition    = true;
                    positionOffset = attribute.offset;
                }
                validatedMask.Set(semantic);
                validatedAttributes.push_back({.location      = static_cast<uint32_t>(validatedAttributes.size()),
                                               .binding       = 0,
                                               .offset        = attribute.offset,
                                               .format        = format,
                                               .semantic      = shaderSemantic,
                                               .semanticIndex = shaderSemanticIndex});
            }
            if (!hasPosition) {
                return detail::InvalidSceneAsset("Scene mesh requires float3 POSITION");
            }
            if (data.HasSkinInputs()) {
                const auto joints    = std::ranges::find(data.attributes, uint8_t(VertexSemantic::JOINTS), &MeshVertexAttributeData::semantic);
                const auto weights   = std::ranges::find(data.attributes, uint8_t(VertexSemantic::WEIGHTS), &MeshVertexAttributeData::semantic);
                const auto positions = std::ranges::find(data.attributes, uint8_t(VertexSemantic::POSITION), &MeshVertexAttributeData::semantic);
                if (joints->semanticIndex || weights->semanticIndex || positions->semanticIndex) {
                    return detail::InvalidSceneAsset("Skin vertex inputs require semantic index zero");
                }
            }
            if (data.extraLods.size() > MeshAssetData::MAX_EXTRA_LODS) {
                return detail::InvalidSceneAsset("Scene mesh extra LOD count exceeds maximum");
            }

            // Extra LOD metadata was validated in ComputeSceneMeshBulkSpan; slice index buffers from inline or bulk span.
            std::vector<float>                lodDistances;
            std::vector<std::vector<uint8_t>> extraLodBytes;
            lodDistances.reserve(data.extraLods.size());
            extraLodBytes.reserve(data.extraLods.size());
            for (size_t lodIdx = 0; lodIdx < data.extraLods.size(); ++lodIdx) {
                const auto          &extra = data.extraLods[lodIdx];
                std::vector<uint8_t> lodIndices;
                if (lodIdx < data.extraLodIndexData.size() && !data.extraLodIndexData[lodIdx].empty()) {
                    lodIndices = data.extraLodIndexData[lodIdx];
                } else if (!sliceFromBulk(extra.indexOffset, extra.indexSize, lodIndices)) {
                    return detail::InvalidSceneAsset("Scene mesh extra LOD indices are missing or truncated");
                }
                if (lodIndices.size() != extra.indexSize) {
                    return detail::InvalidSceneAsset("Scene mesh extra LOD indices are missing or truncated");
                }
                lodDistances.push_back(extra.distance);
                extraLodBytes.push_back(std::move(lodIndices));
            }

            if (CanUseMeshBuilder(data)) {
                MeshBuilder                         builder;
                const uint32_t                      vc = data.vertexCount;
                std::vector<Vector3>                positions(vc);
                std::vector<Vector3>                normals;
                std::vector<Vector4>                tangents;
                std::array<std::vector<Vector2>, 4> uvs;
                std::vector<Vector4>                colors;
                std::vector<std::array<uint8_t, 4>> joints;
                std::vector<Vector4>                weights;

                for (const auto &attr : data.attributes) {
                    const auto semantic = static_cast<VertexSemantic>(attr.semantic);
                    switch (semantic) {
                    case VertexSemantic::POSITION:
                        for (uint32_t v = 0; v < vc; ++v) {
                            std::memcpy(&positions[v], vertices.data() + static_cast<size_t>(v) * data.vertexStride + attr.offset, sizeof(Vector3));
                        }
                        break;
                    case VertexSemantic::NORMAL:
                        normals.resize(vc);
                        for (uint32_t v = 0; v < vc; ++v) {
                            std::memcpy(&normals[v], vertices.data() + static_cast<size_t>(v) * data.vertexStride + attr.offset, sizeof(Vector3));
                        }
                        break;
                    case VertexSemantic::TANGENT:
                        tangents.resize(vc);
                        for (uint32_t v = 0; v < vc; ++v) {
                            std::memcpy(&tangents[v], vertices.data() + static_cast<size_t>(v) * data.vertexStride + attr.offset, sizeof(Vector4));
                        }
                        break;
                    case VertexSemantic::UV1:
                    case VertexSemantic::UV2:
                    case VertexSemantic::UV3:
                    case VertexSemantic::UV4: {
                        const uint32_t uvIdx = static_cast<uint32_t>(semantic) - static_cast<uint32_t>(VertexSemantic::UV1);
                        uvs[uvIdx].resize(vc);
                        for (uint32_t v = 0; v < vc; ++v) {
                            std::memcpy(&uvs[uvIdx][v], vertices.data() + static_cast<size_t>(v) * data.vertexStride + attr.offset, sizeof(Vector2));
                        }
                        break;
                    }
                    case VertexSemantic::COLOR:
                        colors.resize(vc);
                        for (uint32_t v = 0; v < vc; ++v) {
                            std::memcpy(&colors[v], vertices.data() + static_cast<size_t>(v) * data.vertexStride + attr.offset, sizeof(Vector4));
                        }
                        break;
                    case VertexSemantic::JOINTS:
                        joints.resize(vc);
                        for (uint32_t v = 0; v < vc; ++v) {
                            std::memcpy(joints[v].data(), vertices.data() + static_cast<size_t>(v) * data.vertexStride + attr.offset, 4u);
                        }
                        break;
                    case VertexSemantic::WEIGHTS:
                        weights.resize(vc);
                        for (uint32_t v = 0; v < vc; ++v) {
                            std::memcpy(&weights[v], vertices.data() + static_cast<size_t>(v) * data.vertexStride + attr.offset, sizeof(Vector4));
                        }
                        break;
                    default: break;
                    }
                }

                builder.SetPositions(positions);
                if (!normals.empty()) {
                    builder.SetNormals(normals);
                }
                if (!tangents.empty()) {
                    builder.SetTangents(tangents);
                }
                if (!uvs[0].empty()) {
                    builder.SetUV0(uvs[0]);
                }
                if (!uvs[1].empty()) {
                    builder.SetUV1(uvs[1]);
                }
                if (!uvs[2].empty()) {
                    builder.SetUV2(uvs[2]);
                }
                if (!uvs[3].empty()) {
                    builder.SetUV3(uvs[3]);
                }
                if (!colors.empty()) {
                    builder.SetColors(colors);
                }
                if (!joints.empty() && !weights.empty()) {
                    builder.SetSkinWeights(joints, weights);
                }

                std::vector<uint32_t> lod0Indices;
                if (!ReadIndicesToU32(indices, indexType, data.indexCount, lod0Indices)) {
                    return detail::InvalidSceneAsset("Scene mesh indices are incomplete");
                }
                builder.SetIndices(lod0Indices);
                for (const auto &section : data.subMeshes) {
                    builder.AddSubMesh(section.indexOffset, section.indexCount, 0u, section.materialIndex);
                }

                AABB posBounds(positions[0], positions[0]);
                for (const auto &p : positions) {
                    posBounds.min.x = std::min(posBounds.min.x, p.x);
                    posBounds.min.y = std::min(posBounds.min.y, p.y);
                    posBounds.min.z = std::min(posBounds.min.z, p.z);
                    posBounds.max.x = std::max(posBounds.max.x, p.x);
                    posBounds.max.y = std::max(posBounds.max.y, p.y);
                    posBounds.max.z = std::max(posBounds.max.z, p.z);
                }
                const auto extraThresholds = ComputeExtraLodThresholds(posBounds, data.extraLods);

                for (size_t lodIdx = 0; lodIdx < data.extraLods.size(); ++lodIdx) {
                    const auto           &extra = data.extraLods[lodIdx];
                    std::vector<uint32_t> lodIndicesU32;
                    if (!ReadIndicesToU32(extraLodBytes[lodIdx], indexType, extra.indexCount, lodIndicesU32)) {
                        return detail::InvalidSceneAsset("Scene mesh extra LOD indices are incomplete");
                    }
                    std::vector<MeshSubMeshRange> subRanges;
                    subRanges.reserve(extra.subMeshes.size());
                    for (const auto &section : extra.subMeshes) {
                        subRanges.push_back(MeshSubMeshRange{
                            .firstIndex   = section.indexOffset,
                            .indexCount   = section.indexCount,
                            .vertexOffset = 0u,
                            .materialSlot = section.materialIndex,
                        });
                    }
                    builder.AddLod(lodIndicesU32, extraThresholds[lodIdx], subRanges);
                }

                auto built = builder.Build();
                if (const auto *err = std::get_if<FrameError>(&built)) {
                    return detail::InvalidSceneAsset(err->message);
                }
                auto geom = std::get<MeshGeometryData>(std::move(built));
                if (geom.vertexBytes.size() + geom.indexBytes.size() > detail::MAX_SCENE_MESH_BYTES) {
                    return detail::InvalidSceneAsset("Scene mesh payload exceeds buffer limit");
                }
                if (outLodDistances) {
                    *outLodDistances = std::move(lodDistances);
                }
                return geom;
            }

            // Fallback for meshes with custom non-standard vertex attributes (e.g. F_R32 or semanticIndex > 0).
            if ((data.vertexStride % 4u) != 0u) {
                return detail::InvalidSceneAsset("Custom scene mesh vertex stride must be 4-byte aligned");
            }
            AABB computedBounds{
                Vector3{std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max()},
                Vector3{std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest()},
            };
            for (uint32_t v = 0; v < data.vertexCount; ++v) {
                Vector3 pos{};
                std::memcpy(&pos, vertices.data() + static_cast<size_t>(v) * data.vertexStride + positionOffset, sizeof(Vector3));
                if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z)) {
                    return detail::InvalidSceneAsset("Scene mesh position contains non-finite value");
                }
                computedBounds.min.x = std::min(computedBounds.min.x, pos.x);
                computedBounds.min.y = std::min(computedBounds.min.y, pos.y);
                computedBounds.min.z = std::min(computedBounds.min.z, pos.z);
                computedBounds.max.x = std::max(computedBounds.max.x, pos.x);
                computedBounds.max.y = std::max(computedBounds.max.y, pos.y);
                computedBounds.max.z = std::max(computedBounds.max.z, pos.z);
            }

            MeshGeometryData out;
            out.vertexCount  = data.vertexCount;
            out.vertexStride = data.vertexStride;
            out.semanticMask = validatedMask;
            out.attributes   = std::move(validatedAttributes);
            out.vertexBytes  = std::move(vertices);
            out.indexType    = indexType;
            out.bounds       = computedBounds;

            const auto appendFallbackLod = [&](const std::vector<uint8_t> &lodBytes, uint32_t lodIndexCount,
                                               const std::vector<MeshSubMeshData> &lodSubMeshes, float threshold) -> std::optional<RendererError> {
                const uint64_t alignedOffset = (out.indexBytes.size() + 3ull) & ~3ull;
                if (!BulkSliceFits(alignedOffset, lodBytes.size(), detail::MAX_SCENE_MESH_BYTES) ||
                    out.vertexBytes.size() + alignedOffset + lodBytes.size() > detail::MAX_SCENE_MESH_BYTES) {
                    return detail::InvalidSceneAsset("Scene mesh LOD payload exceeds buffer limit");
                }
                out.indexBytes.resize(alignedOffset);
                out.indexBytes.insert(out.indexBytes.end(), lodBytes.begin(), lodBytes.end());
                out.indexBytes.resize((out.indexBytes.size() + 3ull) & ~3ull);

                MeshLodDesc lod;
                lod.indexOffset         = static_cast<uint32_t>(alignedOffset);
                lod.indexCount          = lodIndexCount;
                lod.indexType           = indexType;
                lod.screenSizeThreshold = threshold;
                if (lodSubMeshes.empty()) {
                    lod.subMeshes.push_back(MeshSubMeshRange{.firstIndex = 0u, .indexCount = lodIndexCount, .vertexOffset = 0u, .materialSlot = 0u});
                } else {
                    for (const auto &section : lodSubMeshes) {
                        if ((section.indexCount == 0u) || !BulkSliceFits(section.indexOffset, section.indexCount, lodIndexCount)) {
                            return detail::InvalidSceneAsset("Scene mesh section exceeds its index range");
                        }
                        lod.subMeshes.push_back(MeshSubMeshRange{
                            .firstIndex   = section.indexOffset,
                            .indexCount   = section.indexCount,
                            .vertexOffset = 0u,
                            .materialSlot = section.materialIndex,
                        });
                    }
                }
                out.lods.push_back(std::move(lod));
                return std::nullopt;
            };

            if (const auto err = appendFallbackLod(indices, data.indexCount, data.subMeshes, 1.0f)) {
                return *err;
            }
            const auto fallbackThresholds = ComputeExtraLodThresholds(computedBounds, data.extraLods);
            for (size_t lodIdx = 0; lodIdx < data.extraLods.size(); ++lodIdx) {
                if (const auto err = appendFallbackLod(extraLodBytes[lodIdx], data.extraLods[lodIdx].indexCount, data.extraLods[lodIdx].subMeshes,
                                                       fallbackThresholds[lodIdx])) {
                    return *err;
                }
            }
            if (!out.IsValid()) {
                return detail::InvalidSceneAsset("Custom scene mesh failed geometry validation");
            }
            if (outLodDistances) {
                *outLodDistances = std::move(lodDistances);
            }
            return out;
        }

    } // namespace detail

    std::variant<RendererError, MeshGeometryData>
    ConvertSceneMeshGeometry(const Asset<Mesh> &asset, RendererInfo info, std::vector<float> *outLodDistances)
    {
        bool          needsBulk = false;
        uint64_t      spanOff   = 0;
        uint64_t      spanSize  = 0;
        RendererError error;
        if (!detail::ComputeSceneMeshBulkSpan(asset, info, needsBulk, spanOff, spanSize, error)) {
            return error;
        }
        std::vector<uint8_t> bulk;
        if (needsBulk && !ReadBulkExact(asset, spanOff, spanSize, bulk)) {
            return detail::InvalidSceneAsset("Scene mesh bulk read is incomplete");
        }
        return detail::ConvertSceneMeshGeometryWithBulk(asset, info, bulk, spanOff, outLodDistances);
    }

    SceneSkeletalResult
    AssetResourceFeeder::Impl::ResolveSkeletalLocked(const Uuid &id, const Uuid &material, const Uuid &skinId, const Uuid &rigId, RendererInfo info)
    {
        if (!IsValidScenePipelineProfile(info.pipelineProfile)) {
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Skeletal resolution pipelineProfile is out of range"};
        }
        const SkeletalKey key{id, material, skinId, rigId, info.backend, ResolveScenePipelineProfile(info.pipelineProfile)};
        const auto        found = skeletalCache.find(key);
        if (found != skeletalCache.end() && !found->second.dirty && found->second.value) {
            return found->second.value;
        }
        const auto failOrErase = [&](RendererError err) -> SceneSkeletalResult {
            if (found != skeletalCache.end()) {
                skeletalCache.erase(found);
                sourceRevision.fetch_add(1u, std::memory_order_release);
            }
            return err;
        };

        const auto geometry = ResolveGeometryLocked(id, material, info, true, false);
        if (const auto *error = std::get_if<RendererError>(&geometry)) {
            return failOrErase(*error);
        }
        const auto *ready = std::get_if<std::shared_ptr<const SceneMeshResources>>(&geometry);
        if (!ready || !*ready) {
            return {};
        }

        const auto skinAsset = LoadAssetLocked(skinId);
        if (!skinAsset || skinAsset->GetType() != Name("AuroraSkin")) {
            return failOrErase(detail::InvalidSceneAsset("Skeletal mesh requires an explicit AuroraSkin asset"));
        }
        if (skinAsset->GetStatus() == AssetBase::Status::FAILED) {
            return failOrErase(detail::InvalidSceneAsset("Skeletal mesh Skin failed to load"));
        }
        if (!skinAsset->IsLoaded()) {
            return {};
        }
        const auto *rigSource = Interface<ISkeletalRigSource>::Get()->GetApi();
        if (!rigSource) {
            return failOrErase(RendererError{RendererErrorCode::UNSUPPORTED, "Skeletal mesh requires an ISkeletalRigSource provider"});
        }
        auto rig = rigSource->ResolveRig(rigId);
        if (rig.state == SkeletalPoseState::Pending) {
            return {};
        }
        if (rig.state != SkeletalPoseState::Ready) {
            return failOrErase(detail::InvalidSceneAsset(rig.diagnostic.empty() ? "Skeletal mesh Skeleton failed to resolve" : rig.diagnostic));
        }
        const auto meshAsset = LoadAssetLocked(id);
        if (!meshAsset || meshAsset->GetType() != AssetTraits<Mesh>::ASSET_TYPE || meshAsset->GetStatus() == AssetBase::Status::FAILED) {
            return failOrErase(detail::InvalidSceneAsset("Skeletal mesh Mesh asset failed to resolve"));
        }
        if (!meshAsset->IsLoaded()) {
            return {};
        }
        const auto mesh = std::static_pointer_cast<Asset<Mesh>>(meshAsset);
        SkinStatus skinStatus;
        const auto skin = FetchOrCreateSkinByAsset(std::static_pointer_cast<Asset<Skin>>(skinAsset), &skinStatus);
        if (!skin) {
            return failOrErase(detail::InvalidSceneAsset(skinStatus.message));
        }
        const auto    &data   = mesh->Data();
        auto           result = std::make_shared<SceneSkeletalResources>();
        SkinBindingKey bindingKey{id,
                                  skinId,
                                  rigId,
                                  mesh->GetRevision(),
                                  skinAsset->GetRevision(),
                                  rig.version.revision,
                                  rig.targetLayout.signature,
                                  mesh->GetInstanceId(),
                                  skinAsset->GetInstanceId(),
                                  rig.version.generation};
        skinStatus = skinBindings.Resolve(data.skinInput, *skin, rig.targetLayout, bindingKey, result->binding);
        if (!skinStatus) {
            return failOrErase(detail::InvalidSceneAsset(skinStatus.message));
        }
        result->geometry        = *ready;
        result->skeleton        = {rigId, rig.version.generation, rig.version.revision, rig.targetLayout.signature};
        result->referenceModels = std::move(rig.targetLayout.referenceModels);
        result->slotBounds      = data.slotBounds;
        if (found != skeletalCache.end()) {
            const bool hadPrevious = found->second.value != nullptr;
            found->second          = CachedSkeletalEntry{.value = result, .dirty = false};
            if (hadPrevious) {
                sourceRevision.fetch_add(1u, std::memory_order_release);
            }
        } else {
            skeletalCache.emplace(key, CachedSkeletalEntry{.value = result, .dirty = false});
        }
        return std::shared_ptr<const SceneSkeletalResources>(std::move(result));
    }

    SceneResourceResult
    AssetResourceFeeder::Impl::ResolveGeometryLocked(const Uuid &id, const Uuid &overrideMaterial, RendererInfo info, bool skeletal, bool instanced)
    {
        if (!IsValidScenePipelineProfile(info.pipelineProfile)) {
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Geometry resolution pipelineProfile is out of range"};
        }
        const SceneMeshKey key{id, overrideMaterial, info.backend, skeletal, instanced, ResolveScenePipelineProfile(info.pipelineProfile)};
        const auto         found = sceneMeshCache.find(key);
        if (found != sceneMeshCache.end() && !found->second.dirty && found->second.value) {
            return found->second.value;
        }
        const auto failOrErase = [&](RendererError err) -> SceneResourceResult {
            if (found != sceneMeshCache.end()) {
                sceneMeshCache.erase(found);
                sourceRevision.fetch_add(1u, std::memory_order_release);
            }
            return err;
        };

        const auto meshRes = AcquireMeshLocked(id, info, true, skeletal);
        if (std::holds_alternative<std::monostate>(meshRes)) {
            return {};
        }
        if (const auto *error = std::get_if<RendererError>(&meshRes)) {
            return failOrErase(*error);
        }
        const CachedMeshEntry  &meshEntry = *std::get<CachedMeshEntry *>(meshRes);
        const RenderResourceKey meshKey{id, meshEntry.revision, 1u};

        auto result = std::make_shared<SceneMeshResources>();
        result->meshes.push_back(meshEntry.proxy);
        result->lod0SubMeshCount = meshEntry.subMeshCount;

        VertexSemanticMask mask = meshEntry.semanticMask;
        if (instanced) {
            mask.Set(VertexSemantic::INSTANCE);
        }

        const size_t                                                  count = std::max<size_t>(1u, meshEntry.subMeshMaterialSlots.size());
        std::map<Uuid, std::shared_ptr<const SceneMaterialResources>> resolvedMaterials;
        for (uint32_t part = 0; part < count; ++part) {
            const uint32_t slot = meshEntry.subMeshMaterialSlots.empty() ? 0u : meshEntry.subMeshMaterialSlots[part];
            if (!meshEntry.materials.empty() && slot >= meshEntry.materials.size()) {
                return failOrErase(detail::InvalidSceneAsset("Scene mesh material slot exceeds its table"));
            }
            Uuid materialId;
            if (slot == 0u && overrideMaterial) {
                materialId = overrideMaterial;
            } else if (!meshEntry.materials.empty() && meshEntry.materials[slot]) {
                materialId = meshEntry.materials[slot];
            }
            if (!materialId) {
                return failOrErase(detail::InvalidSceneAsset("Scene mesh requires cooked material slots or an explicit override; recook this asset"));
            }
            auto matIt = resolvedMaterials.find(materialId);
            if (matIt == resolvedMaterials.end()) {
                const auto resolved = ResolveMaterialLocked(materialId, info, mask, skeletal);
                if (const auto *error = std::get_if<RendererError>(&resolved)) {
                    return failOrErase(*error);
                }
                const auto *ready = std::get_if<std::shared_ptr<const SceneMaterialResources>>(&resolved);
                if (!ready || !*ready) {
                    return {};
                }
                matIt = resolvedMaterials.emplace(materialId, *ready).first;
                if ((*ready)->materialProxy.IsValid()) {
                    result->materials.push_back((*ready)->materialProxy);
                }
                if ((*ready)->instanceProxy.IsValid()) {
                    result->materialInstances.push_back((*ready)->instanceProxy);
                }
                for (const auto &tex : (*ready)->dependencyTextures) {
                    if (tex.IsValid()) {
                        result->textures.push_back(tex);
                    }
                }
            }
            const auto &matRes = *matIt->second;
            result->parts.push_back(SceneResourcePart{
                .part           = part,
                .mesh           = {.resource = meshKey, .bindingRevision = 1},
                .material       = {.resource = matRes.resource, .bindingRevision = 1},
                .meshHandle     = meshEntry.proxy.GetHandle(),
                .materialHandle = matRes.instanceProxy.GetHandle(),
                .surface        = matRes.surface,
            });
        }
        if (found != sceneMeshCache.end()) {
            const bool hadPrevious = found->second.value != nullptr;
            found->second          = CachedSceneMeshEntry{.value = result, .dirty = false};
            if (hadPrevious) {
                sourceRevision.fetch_add(1u, std::memory_order_release);
            }
        } else {
            sceneMeshCache.emplace(key, CachedSceneMeshEntry{.value = result, .dirty = false});
        }
        return std::shared_ptr<const SceneMeshResources>(std::move(result));
    }

} // namespace sky::aurora
