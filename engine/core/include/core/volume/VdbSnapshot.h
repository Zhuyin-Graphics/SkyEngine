//
// Created on 2026/12/20.
//

#pragma once

#include <core/volume/VdbTree.h>
#include <core/volume/VdbTypes.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>
#include <vector>

namespace sky {

    // SkyEngine binary VDB snapshot v1 constants (little-endian, 16-byte aligned sections, < 4 GiB).
    inline constexpr uint32_t VDB_SNAPSHOT_MAGIC                  = 0x56444253u; // "SBDV"
    inline constexpr uint32_t VDB_SNAPSHOT_VERSION_V1             = 1u;
    inline constexpr uint32_t VDB_SNAPSHOT_SECTION_ALIGNMENT      = 16u;
    inline constexpr uint32_t VDB_SNAPSHOT_HEADER_BYTES           = 80u;
    inline constexpr uint32_t VDB_SNAPSHOT_ROOT_ENTRY_BYTES       = 32u;
    inline constexpr uint32_t VDB_SNAPSHOT_MASK_WORDS             = 16u; // 512 bits
    inline constexpr uint32_t VDB_SNAPSHOT_MASK_BYTES             = VDB_SNAPSHOT_MASK_WORDS * 4u;
    inline constexpr uint32_t VDB_SNAPSHOT_INTERNAL_CHILD_OFFSET  = 0u;
    inline constexpr uint32_t VDB_SNAPSHOT_INTERNAL_ACTIVE_OFFSET = 64u;
    inline constexpr uint32_t VDB_SNAPSHOT_INTERNAL_INDEX_OFFSET  = 128u;
    inline constexpr uint32_t VDB_SNAPSHOT_INTERNAL_VALUE_OFFSET  = 128u + VDB_INTERNAL_SLOTS * 4u; // 2176
    inline constexpr uint32_t VDB_SNAPSHOT_LEAF_ACTIVE_OFFSET     = 0u;
    inline constexpr uint32_t VDB_SNAPSHOT_LEAF_VALUE_OFFSET      = 64u;
    inline constexpr uint32_t VDB_SNAPSHOT_ROOT_FLAG_IS_CHILD     = 1u << 0u;
    inline constexpr uint32_t VDB_SNAPSHOT_ROOT_FLAG_TILE_ACTIVE  = 1u << 1u;
    inline constexpr uint32_t VDB_SNAPSHOT_MAX_BYTES              = std::numeric_limits<uint32_t>::max();

    struct VdbSnapshotHeader {
        uint32_t           magic                 = 0u;
        uint32_t           version               = 0u;
        VdbTopologyProfile topologyProfile       = VdbTopologyProfile::Compact64;
        VdbValueType       valueType             = VdbValueType::Float32;
        uint32_t           valueStride           = 0u;
        uint32_t           flags                 = 0u;
        uint32_t           totalSize             = 0u;
        uint32_t           rootSectionOffset     = 0u;
        uint32_t           rootCount             = 0u;
        uint32_t           internalSectionOffset = 0u;
        uint32_t           internalCount         = 0u;
        uint32_t           leafSectionOffset     = 0u;
        uint32_t           leafCount             = 0u;
        uint32_t           backgroundRaw[3]      = {0u, 0u, 0u};
    };

    // Explicit value codecs for whitelisted v1 GPU-encodable types.
    template <typename T>
    struct VdbSnapshotCodec {
        static constexpr bool SUPPORTED = false;
    };

    template <>
    struct VdbSnapshotCodec<float> {
        static constexpr bool         SUPPORTED  = true;
        static constexpr VdbValueType VALUE_TYPE = VdbValueType::Float32;
        static constexpr uint32_t     WORD_COUNT = 1u;

        static void EncodeWords(float value, uint32_t outWords[3]) noexcept
        {
            outWords[0] = std::bit_cast<uint32_t>(value);
            outWords[1] = 0u;
            outWords[2] = 0u;
        }

        static float DecodeWords(const uint32_t words[3]) noexcept
        {
            return std::bit_cast<float>(words[0]);
        }
    };

    template <>
    struct VdbSnapshotCodec<int32_t> {
        static constexpr bool         SUPPORTED  = true;
        static constexpr VdbValueType VALUE_TYPE = VdbValueType::Int32;
        static constexpr uint32_t     WORD_COUNT = 1u;

        static void EncodeWords(int32_t value, uint32_t outWords[3]) noexcept
        {
            outWords[0] = static_cast<uint32_t>(value);
            outWords[1] = 0u;
            outWords[2] = 0u;
        }

        static int32_t DecodeWords(const uint32_t words[3]) noexcept
        {
            return static_cast<int32_t>(words[0]);
        }
    };

    template <>
    struct VdbSnapshotCodec<uint32_t> {
        static constexpr bool         SUPPORTED  = true;
        static constexpr VdbValueType VALUE_TYPE = VdbValueType::Uint32;
        static constexpr uint32_t     WORD_COUNT = 1u;

        static void EncodeWords(uint32_t value, uint32_t outWords[3]) noexcept
        {
            outWords[0] = value;
            outWords[1] = 0u;
            outWords[2] = 0u;
        }

        static uint32_t DecodeWords(const uint32_t words[3]) noexcept
        {
            return words[0];
        }
    };

    template <>
    struct VdbSnapshotCodec<Vector3> {
        static constexpr bool         SUPPORTED  = true;
        static constexpr VdbValueType VALUE_TYPE = VdbValueType::Float32x3;
        static constexpr uint32_t     WORD_COUNT = 3u;

        static void EncodeWords(const Vector3 &value, uint32_t outWords[3]) noexcept
        {
            outWords[0] = std::bit_cast<uint32_t>(value.x);
            outWords[1] = std::bit_cast<uint32_t>(value.y);
            outWords[2] = std::bit_cast<uint32_t>(value.z);
        }

        static Vector3 DecodeWords(const uint32_t words[3]) noexcept
        {
            return Vector3(
                std::bit_cast<float>(words[0]),
                std::bit_cast<float>(words[1]),
                std::bit_cast<float>(words[2]));
        }
    };

    // Little-endian explicit byte helpers and non-template layout/validation functions.
    uint32_t VdbReadU32LE(const uint8_t *ptr) noexcept;
    int32_t  VdbReadI32LE(const uint8_t *ptr) noexcept;
    void     VdbWriteU32LE(uint8_t *ptr, uint32_t value) noexcept;
    void     VdbWriteI32LE(uint8_t *ptr, int32_t value) noexcept;

    uint32_t  GetVdbSnapshotInternalRecordBytes(VdbValueType valueType) noexcept;
    uint32_t  GetVdbSnapshotLeafRecordBytes(VdbValueType valueType) noexcept;
    VdbStatus TryComputeVdbSnapshotLayout(VdbValueType       valueType,
                                          uint64_t           rootCount,
                                          uint64_t           internalCount,
                                          uint64_t           leafCount,
                                          VdbSnapshotHeader &outHeader) noexcept;
    void      WriteVdbSnapshotHeader(uint8_t *dst, const VdbSnapshotHeader &header) noexcept;
    VdbStatus ValidateVdbSnapshotBuffer(std::span<const uint8_t> bytes, VdbSnapshotHeader &outHeader);
    bool      FindVdbSnapshotRootEntry(std::span<const uint8_t> bytes,
                                       const VdbSnapshotHeader &header,
                                       const VdbCoord          &rootBlock,
                                       uint32_t                &outRootByteOffset) noexcept;

    // Independent owner of an immutable, validated VDB snapshot byte buffer.
    class VdbSnapshot {
    public:
        VdbSnapshot() = default;

        bool IsValid() const noexcept
        {
            return !bytes.empty() && header.magic == VDB_SNAPSHOT_MAGIC;
        }

        std::span<const uint8_t> GetBytes() const noexcept
        {
            return bytes;
        }

        size_t GetByteSize() const noexcept
        {
            return bytes.size();
        }

        const VdbSnapshotHeader &GetHeader() const noexcept
        {
            return header;
        }

    private:
        friend struct detail::VdbTreeSnapshotAccess;

        std::vector<uint8_t> bytes;
        VdbSnapshotHeader    header;
    };

    // Non-owning validated CPU reference reader; snapshot owner must outlive every view.
    template <typename T>
    class VdbSnapshotView {
    public:
        VdbSnapshotView() = default;

        bool IsValid() const noexcept
        {
            return valid;
        }

        const VdbSnapshotHeader &GetHeader() const noexcept
        {
            return header;
        }

        T GetBackground() const noexcept
        {
            if constexpr (VdbSnapshotCodec<T>::SUPPORTED) {
                return VdbSnapshotCodec<T>::DecodeWords(header.backgroundRaw);
            } else {
                return T{};
            }
        }

        VdbSample<T> Read(const VdbCoord &coord) const noexcept
        {
            if constexpr (!VdbSnapshotCodec<T>::SUPPORTED) {
                return VdbSample<T>{};
            } else {
                if (!valid) {
                    return VdbSample<T>{};
                }

                const VdbAddress addr         = VdbDecomposeCoord(coord);
                uint32_t         rootOffset   = 0u;
                if (!FindVdbSnapshotRootEntry(bytes, header, addr.rootBlock, rootOffset)) {
                    return VdbSample<T>{VdbSnapshotCodec<T>::DecodeWords(header.backgroundRaw), false};
                }

                const uint8_t *base      = bytes.data();
                const uint32_t rootFlags = VdbReadU32LE(base + rootOffset + 12u);
                if ((rootFlags & VDB_SNAPSHOT_ROOT_FLAG_IS_CHILD) == 0u) {
                    uint32_t rawWords[3] = {
                        VdbReadU32LE(base + rootOffset + 20u),
                        VdbReadU32LE(base + rootOffset + 24u),
                        VdbReadU32LE(base + rootOffset + 28u),
                    };
                    return VdbSample<T>{
                        VdbSnapshotCodec<T>::DecodeWords(rawWords),
                        (rootFlags & VDB_SNAPSHOT_ROOT_FLAG_TILE_ACTIVE) != 0u,
                    };
                }

                const uint32_t internalIndex = VdbReadU32LE(base + rootOffset + 16u);
                const uint32_t internalStride = GetVdbSnapshotInternalRecordBytes(header.valueType);
                const uint32_t internalBase   = header.internalSectionOffset + internalIndex * internalStride;

                const uint32_t slotWord  = addr.internalSlot >> 5u;
                const uint32_t slotBit   = 1u << (addr.internalSlot & 31u);
                const uint32_t childWord = VdbReadU32LE(base + internalBase + VDB_SNAPSHOT_INTERNAL_CHILD_OFFSET + slotWord * 4u);
                if ((childWord & slotBit) == 0u) {
                    const uint32_t activeWord =
                        VdbReadU32LE(base + internalBase + VDB_SNAPSHOT_INTERNAL_ACTIVE_OFFSET + slotWord * 4u);
                    const uint32_t valOffset =
                        internalBase + VDB_SNAPSHOT_INTERNAL_VALUE_OFFSET + addr.internalSlot * header.valueStride;
                    return VdbSample<T>{
                        DecodeValueAt(base + valOffset),
                        (activeWord & slotBit) != 0u,
                    };
                }

                const uint32_t leafIndex =
                    VdbReadU32LE(base + internalBase + VDB_SNAPSHOT_INTERNAL_INDEX_OFFSET + addr.internalSlot * 4u);
                const uint32_t leafStride = GetVdbSnapshotLeafRecordBytes(header.valueType);
                const uint32_t leafBase   = header.leafSectionOffset + leafIndex * leafStride;

                const uint32_t voxelWord  = addr.leafVoxel >> 5u;
                const uint32_t voxelBit   = 1u << (addr.leafVoxel & 31u);
                const uint32_t activeWord = VdbReadU32LE(base + leafBase + VDB_SNAPSHOT_LEAF_ACTIVE_OFFSET + voxelWord * 4u);
                const uint32_t valOffset  = leafBase + VDB_SNAPSHOT_LEAF_VALUE_OFFSET + addr.leafVoxel * header.valueStride;
                return VdbSample<T>{
                    DecodeValueAt(base + valOffset),
                    (activeWord & voxelBit) != 0u,
                };
            }
        }

    private:
        template <typename U>
        friend VdbStatus ValidateVdbSnapshot(std::span<const uint8_t> bytes, VdbSnapshotView<U> &outView);

        static T DecodeValueAt(const uint8_t *ptr) noexcept
        {
            uint32_t rawWords[3] = {0u, 0u, 0u};
            for (uint32_t w = 0u; w < VdbSnapshotCodec<T>::WORD_COUNT; ++w) {
                rawWords[w] = VdbReadU32LE(ptr + w * 4u);
            }
            return VdbSnapshotCodec<T>::DecodeWords(rawWords);
        }

        std::span<const uint8_t> bytes;
        VdbSnapshotHeader        header;
        bool                     valid = false;
    };

    namespace detail {
        struct VdbTreeSnapshotAccess {
            template <typename T>
            static VdbStatus Build(const VdbTree<T> &tree, VdbSnapshot &outSnapshot)
            {
                if constexpr (!VdbSnapshotCodec<T>::SUPPORTED) {
                    (void)tree;
                    (void)outSnapshot;
                    return VdbStatus::UnsupportedType;
                } else {
                    using RootEntry    = typename VdbTree<T>::RootEntry;
                    using InternalNode = typename VdbTree<T>::InternalNode;
                    using LeafNode     = typename VdbTree<T>::LeafNode;

                    std::vector<std::pair<VdbCoord, const RootEntry *>> sortedRoots;
                    sortedRoots.reserve(tree.roots.size());
                    uint64_t internalCount = 0u;
                    uint64_t leafCount     = 0u;

                    for (const auto &[key, entry] : tree.roots) {
                        sortedRoots.emplace_back(key, &entry);
                        if (entry.isChild) {
                            ++internalCount;
                            leafCount += static_cast<uint64_t>(entry.child->childMask.count());
                        }
                    }

                    std::sort(sortedRoots.begin(), sortedRoots.end(), [](const auto &lhs, const auto &rhs) {
                        return lhs.first < rhs.first;
                    });

                    VdbSnapshotHeader header;
                    const VdbStatus   layoutStatus = TryComputeVdbSnapshotLayout(
                        VdbSnapshotCodec<T>::VALUE_TYPE,
                        static_cast<uint64_t>(sortedRoots.size()),
                        internalCount,
                        leafCount,
                        header);
                    if (layoutStatus != VdbStatus::Ok) {
                        return layoutStatus;
                    }

                    VdbSnapshotCodec<T>::EncodeWords(tree.background, header.backgroundRaw);

                    // Zero-initialized vector guarantees deterministic zero padding everywhere.
                    std::vector<uint8_t> buffer(header.totalSize, 0u);
                    uint8_t             *dst = buffer.data();
                    WriteVdbSnapshotHeader(dst, header);

                    const uint32_t internalRecordBytes = GetVdbSnapshotInternalRecordBytes(header.valueType);
                    const uint32_t leafRecordBytes     = GetVdbSnapshotLeafRecordBytes(header.valueType);

                    uint32_t nextInternalIndex = 0u;
                    uint32_t nextLeafIndex     = 0u;

                    for (uint32_t r = 0u; r < header.rootCount; ++r) {
                        const VdbCoord  &key      = sortedRoots[r].first;
                        const RootEntry &entry    = *sortedRoots[r].second;
                        const uint32_t   rootBase = header.rootSectionOffset + r * VDB_SNAPSHOT_ROOT_ENTRY_BYTES;

                        VdbWriteI32LE(dst + rootBase + 0u, key.x);
                        VdbWriteI32LE(dst + rootBase + 4u, key.y);
                        VdbWriteI32LE(dst + rootBase + 8u, key.z);

                        if (!entry.isChild) {
                            const uint32_t rootFlags = entry.tileActive ? VDB_SNAPSHOT_ROOT_FLAG_TILE_ACTIVE : 0u;
                            VdbWriteU32LE(dst + rootBase + 12u, rootFlags);
                            VdbWriteU32LE(dst + rootBase + 16u, 0u);

                            uint32_t tileWords[3] = {0u, 0u, 0u};
                            VdbSnapshotCodec<T>::EncodeWords(entry.tileValue, tileWords);
                            VdbWriteU32LE(dst + rootBase + 20u, tileWords[0]);
                            VdbWriteU32LE(dst + rootBase + 24u, tileWords[1]);
                            VdbWriteU32LE(dst + rootBase + 28u, tileWords[2]);
                            continue;
                        }

                        const uint32_t internalIndex = nextInternalIndex++;
                        VdbWriteU32LE(dst + rootBase + 12u, VDB_SNAPSHOT_ROOT_FLAG_IS_CHILD);
                        VdbWriteU32LE(dst + rootBase + 16u, internalIndex);

                        const InternalNode &internal     = *entry.child;
                        const uint32_t      internalBase = header.internalSectionOffset + internalIndex * internalRecordBytes;

                        uint32_t childWords[VDB_SNAPSHOT_MASK_WORDS]  = {};
                        uint32_t activeWords[VDB_SNAPSHOT_MASK_WORDS] = {};

                        for (uint32_t slot = 0u; slot < VDB_INTERNAL_SLOTS; ++slot) {
                            const uint32_t wordIdx = slot >> 5u;
                            const uint32_t bitMask = 1u << (slot & 31u);

                            if (!internal.childMask.test(slot)) {
                                if (internal.tileActiveMask.test(slot)) {
                                    activeWords[wordIdx] |= bitMask;
                                }
                                uint32_t tileWords[3] = {0u, 0u, 0u};
                                VdbSnapshotCodec<T>::EncodeWords(internal.tileValues[slot], tileWords);
                                const uint32_t valOff =
                                    internalBase + VDB_SNAPSHOT_INTERNAL_VALUE_OFFSET + slot * header.valueStride;
                                for (uint32_t w = 0u; w < VdbSnapshotCodec<T>::WORD_COUNT; ++w) {
                                    VdbWriteU32LE(dst + valOff + w * 4u, tileWords[w]);
                                }
                                continue;
                            }

                            childWords[wordIdx] |= bitMask;
                            const uint32_t leafIndex = nextLeafIndex++;
                            VdbWriteU32LE(dst + internalBase + VDB_SNAPSHOT_INTERNAL_INDEX_OFFSET + slot * 4u, leafIndex);

                            const LeafNode &leaf     = *internal.children[slot];
                            const uint32_t  leafBase = header.leafSectionOffset + leafIndex * leafRecordBytes;

                            uint32_t leafActiveWords[VDB_SNAPSHOT_MASK_WORDS] = {};
                            for (uint32_t v = 0u; v < VDB_LEAF_VOXEL_COUNT; ++v) {
                                if (leaf.activeMask.test(v)) {
                                    leafActiveWords[v >> 5u] |= (1u << (v & 31u));
                                }
                                uint32_t vWords[3] = {0u, 0u, 0u};
                                VdbSnapshotCodec<T>::EncodeWords(leaf.values[v], vWords);
                                const uint32_t vOff = leafBase + VDB_SNAPSHOT_LEAF_VALUE_OFFSET + v * header.valueStride;
                                for (uint32_t w = 0u; w < VdbSnapshotCodec<T>::WORD_COUNT; ++w) {
                                    VdbWriteU32LE(dst + vOff + w * 4u, vWords[w]);
                                }
                            }
                            for (uint32_t w = 0u; w < VDB_SNAPSHOT_MASK_WORDS; ++w) {
                                VdbWriteU32LE(dst + leafBase + VDB_SNAPSHOT_LEAF_ACTIVE_OFFSET + w * 4u, leafActiveWords[w]);
                            }
                        }

                        for (uint32_t w = 0u; w < VDB_SNAPSHOT_MASK_WORDS; ++w) {
                            VdbWriteU32LE(dst + internalBase + VDB_SNAPSHOT_INTERNAL_CHILD_OFFSET + w * 4u, childWords[w]);
                            VdbWriteU32LE(dst + internalBase + VDB_SNAPSHOT_INTERNAL_ACTIVE_OFFSET + w * 4u, activeWords[w]);
                        }
                    }

                    VdbSnapshotHeader verifiedHeader;
                    const VdbStatus   verifyStatus = ValidateVdbSnapshotBuffer(buffer, verifiedHeader);
                    if (verifyStatus != VdbStatus::Ok) {
                        return verifyStatus;
                    }

                    VdbSnapshot candidate;
                    candidate.bytes  = std::move(buffer);
                    candidate.header = verifiedHeader;
                    outSnapshot      = std::move(candidate);
                    return VdbStatus::Ok;
                }
            }
        };
    } // namespace detail

    // Builds an independent snapshot; preserves outSnapshot on any error.
    template <typename T>
    VdbStatus BuildVdbSnapshot(const VdbTree<T> &tree, VdbSnapshot &outSnapshot)
    {
        return detail::VdbTreeSnapshotAccess::Build(tree, outSnapshot);
    }

    // Validates bytes and produces a non-owning view; preserves outView on any error.
    template <typename T>
    VdbStatus ValidateVdbSnapshot(std::span<const uint8_t> bytes, VdbSnapshotView<T> &outView)
    {
        if constexpr (!VdbSnapshotCodec<T>::SUPPORTED) {
            (void)bytes;
            (void)outView;
            return VdbStatus::UnsupportedType;
        } else {
            VdbSnapshotHeader header;
            const VdbStatus   status = ValidateVdbSnapshotBuffer(bytes, header);
            if (status != VdbStatus::Ok) {
                return status;
            }
            if (header.valueType != VdbSnapshotCodec<T>::VALUE_TYPE) {
                return VdbStatus::UnsupportedType;
            }
            VdbSnapshotView<T> candidate;
            candidate.bytes  = bytes;
            candidate.header = header;
            candidate.valid  = true;
            outView          = candidate;
            return VdbStatus::Ok;
        }
    }

    template <typename T>
    VdbStatus ValidateVdbSnapshot(const VdbSnapshot &snapshot, VdbSnapshotView<T> &outView)
    {
        return ValidateVdbSnapshot(snapshot.GetBytes(), outView);
    }

} // namespace sky
