//
// Created on 2026/12/20.
//

#include <core/volume/VdbSnapshot.h>

#include <algorithm>
#include <vector>

namespace sky {

    namespace {
        struct SectionSpan {
            uint32_t start = 0u;
            uint32_t end   = 0u;
        };

        bool AreBytesZero(const uint8_t *ptr, uint32_t count) noexcept
        {
            for (uint32_t i = 0u; i < count; ++i) {
                if (ptr[i] != 0u) {
                    return false;
                }
            }
            return true;
        }

        bool ValidateSection(uint32_t                  offset,
                             uint32_t                  count,
                             uint32_t                  recordBytes,
                             uint32_t                  totalSize,
                             std::vector<SectionSpan> &spans)
        {
            if (count == 0u) {
                return offset == 0u;
            }
            if (offset < VDB_SNAPSHOT_HEADER_BYTES || (offset % VDB_SNAPSHOT_SECTION_ALIGNMENT) != 0u) {
                return false;
            }
            uint32_t sectionBytes = 0u;
            uint32_t sectionEnd   = 0u;
            if (!TryCheckedMulU32(count, recordBytes, sectionBytes) ||
                !TryCheckedAddU32(offset, sectionBytes, sectionEnd) ||
                sectionEnd > totalSize) {
                return false;
            }
            spans.push_back(SectionSpan{offset, sectionEnd});
            return true;
        }
    } // namespace

    uint32_t VdbReadU32LE(const uint8_t *ptr) noexcept
    {
        return static_cast<uint32_t>(ptr[0]) |
               (static_cast<uint32_t>(ptr[1]) << 8u) |
               (static_cast<uint32_t>(ptr[2]) << 16u) |
               (static_cast<uint32_t>(ptr[3]) << 24u);
    }

    int32_t VdbReadI32LE(const uint8_t *ptr) noexcept
    {
        return static_cast<int32_t>(VdbReadU32LE(ptr));
    }

    void VdbWriteU32LE(uint8_t *ptr, uint32_t value) noexcept
    {
        ptr[0] = static_cast<uint8_t>(value & 0xFFu);
        ptr[1] = static_cast<uint8_t>((value >> 8u) & 0xFFu);
        ptr[2] = static_cast<uint8_t>((value >> 16u) & 0xFFu);
        ptr[3] = static_cast<uint8_t>((value >> 24u) & 0xFFu);
    }

    void VdbWriteI32LE(uint8_t *ptr, int32_t value) noexcept
    {
        VdbWriteU32LE(ptr, static_cast<uint32_t>(value));
    }

    uint32_t GetVdbSnapshotInternalRecordBytes(VdbValueType valueType) noexcept
    {
        const uint32_t stride = GetVdbValueStride(valueType);
        if (stride == 0u) {
            return 0u;
        }
        return VDB_SNAPSHOT_INTERNAL_VALUE_OFFSET + VDB_INTERNAL_SLOTS * stride;
    }

    uint32_t GetVdbSnapshotLeafRecordBytes(VdbValueType valueType) noexcept
    {
        const uint32_t stride = GetVdbValueStride(valueType);
        if (stride == 0u) {
            return 0u;
        }
        return VDB_SNAPSHOT_LEAF_VALUE_OFFSET + VDB_LEAF_VOXEL_COUNT * stride;
    }

    VdbStatus TryComputeVdbSnapshotLayout(VdbValueType       valueType,
                                          uint64_t           rootCount,
                                          uint64_t           internalCount,
                                          uint64_t           leafCount,
                                          VdbSnapshotHeader &outHeader) noexcept
    {
        const uint32_t valueStride = GetVdbValueStride(valueType);
        if (valueStride == 0u) {
            return VdbStatus::UnsupportedType;
        }
        if (rootCount > std::numeric_limits<uint32_t>::max() ||
            internalCount > std::numeric_limits<uint32_t>::max() ||
            leafCount > std::numeric_limits<uint32_t>::max()) {
            return VdbStatus::LimitExceeded;
        }

        const uint32_t rCount = static_cast<uint32_t>(rootCount);
        const uint32_t iCount = static_cast<uint32_t>(internalCount);
        const uint32_t lCount = static_cast<uint32_t>(leafCount);

        const uint32_t internalRecordBytes = GetVdbSnapshotInternalRecordBytes(valueType);
        const uint32_t leafRecordBytes     = GetVdbSnapshotLeafRecordBytes(valueType);

        uint32_t rootBytes     = 0u;
        uint32_t internalBytes = 0u;
        uint32_t leafBytes     = 0u;
        if (!TryCheckedMulU32(rCount, VDB_SNAPSHOT_ROOT_ENTRY_BYTES, rootBytes) ||
            !TryCheckedMulU32(iCount, internalRecordBytes, internalBytes) ||
            !TryCheckedMulU32(lCount, leafRecordBytes, leafBytes)) {
            return VdbStatus::LimitExceeded;
        }

        uint32_t cursor            = VDB_SNAPSHOT_HEADER_BYTES;
        uint32_t rootOffset        = 0u;
        uint32_t internalOffset    = 0u;
        uint32_t leafOffset        = 0u;

        if (rCount > 0u) {
            rootOffset = cursor;
            if (!TryCheckedAddU32(cursor, rootBytes, cursor)) {
                return VdbStatus::LimitExceeded;
            }
        }
        if (iCount > 0u) {
            internalOffset = cursor;
            if (!TryCheckedAddU32(cursor, internalBytes, cursor)) {
                return VdbStatus::LimitExceeded;
            }
        }
        if (lCount > 0u) {
            leafOffset = cursor;
            if (!TryCheckedAddU32(cursor, leafBytes, cursor)) {
                return VdbStatus::LimitExceeded;
            }
        }

        VdbSnapshotHeader header;
        header.magic                 = VDB_SNAPSHOT_MAGIC;
        header.version               = VDB_SNAPSHOT_VERSION_V1;
        header.topologyProfile       = VdbTopologyProfile::Compact64;
        header.valueType             = valueType;
        header.valueStride           = valueStride;
        header.flags                 = 0u;
        header.totalSize             = cursor;
        header.rootSectionOffset     = rootOffset;
        header.rootCount             = rCount;
        header.internalSectionOffset = internalOffset;
        header.internalCount         = iCount;
        header.leafSectionOffset     = leafOffset;
        header.leafCount             = lCount;
        outHeader                    = header;
        return VdbStatus::Ok;
    }

    void WriteVdbSnapshotHeader(uint8_t *dst, const VdbSnapshotHeader &header) noexcept
    {
        VdbWriteU32LE(dst + 0u, header.magic);
        VdbWriteU32LE(dst + 4u, header.version);
        VdbWriteU32LE(dst + 8u, static_cast<uint32_t>(header.topologyProfile));
        VdbWriteU32LE(dst + 12u, static_cast<uint32_t>(header.valueType));
        VdbWriteU32LE(dst + 16u, header.valueStride);
        VdbWriteU32LE(dst + 20u, header.flags);
        VdbWriteU32LE(dst + 24u, header.totalSize);
        VdbWriteU32LE(dst + 28u, 0u);
        VdbWriteU32LE(dst + 32u, header.rootSectionOffset);
        VdbWriteU32LE(dst + 36u, header.rootCount);
        VdbWriteU32LE(dst + 40u, header.internalSectionOffset);
        VdbWriteU32LE(dst + 44u, header.internalCount);
        VdbWriteU32LE(dst + 48u, header.leafSectionOffset);
        VdbWriteU32LE(dst + 52u, header.leafCount);
        VdbWriteU32LE(dst + 56u, header.backgroundRaw[0]);
        VdbWriteU32LE(dst + 60u, header.backgroundRaw[1]);
        VdbWriteU32LE(dst + 64u, header.backgroundRaw[2]);
        VdbWriteU32LE(dst + 68u, 0u);
        VdbWriteU32LE(dst + 72u, 0u);
        VdbWriteU32LE(dst + 76u, 0u);
    }

    VdbStatus ValidateVdbSnapshotBuffer(std::span<const uint8_t> bytes, VdbSnapshotHeader &outHeader)
    {
        if (bytes.size() > static_cast<size_t>(VDB_SNAPSHOT_MAX_BYTES)) {
            return VdbStatus::LimitExceeded;
        }
        if (bytes.size() < VDB_SNAPSHOT_HEADER_BYTES) {
            return VdbStatus::InvalidBuffer;
        }

        const uint8_t *base = bytes.data();

        const uint32_t magic = VdbReadU32LE(base + 0u);
        if (magic != VDB_SNAPSHOT_MAGIC) {
            return VdbStatus::InvalidBuffer;
        }

        const uint32_t version = VdbReadU32LE(base + 4u);
        if (version != VDB_SNAPSHOT_VERSION_V1) {
            return VdbStatus::UnsupportedFormat;
        }

        VdbTopologyProfile profile = VdbTopologyProfile::Compact64;
        if (!TryDecodeVdbTopologyProfile(VdbReadU32LE(base + 8u), profile) || profile != VdbTopologyProfile::Compact64) {
            return VdbStatus::UnsupportedFormat;
        }

        VdbValueType valueType = VdbValueType::Float32;
        if (!TryDecodeVdbValueType(VdbReadU32LE(base + 12u), valueType)) {
            return VdbStatus::UnsupportedType;
        }

        const uint32_t expectedStride = GetVdbValueStride(valueType);
        const uint32_t valueStride    = VdbReadU32LE(base + 16u);
        const uint32_t flags          = VdbReadU32LE(base + 20u);
        const uint32_t totalSize      = VdbReadU32LE(base + 24u);
        const uint32_t reserved0      = VdbReadU32LE(base + 28u);
        if (valueStride != expectedStride || flags != 0u || reserved0 != 0u ||
            totalSize != static_cast<uint32_t>(bytes.size())) {
            return VdbStatus::InvalidBuffer;
        }

        const uint32_t reserved1[3] = {
            VdbReadU32LE(base + 68u),
            VdbReadU32LE(base + 72u),
            VdbReadU32LE(base + 76u),
        };
        if (reserved1[0] != 0u || reserved1[1] != 0u || reserved1[2] != 0u) {
            return VdbStatus::InvalidBuffer;
        }

        const uint32_t bgRaw[3] = {
            VdbReadU32LE(base + 56u),
            VdbReadU32LE(base + 60u),
            VdbReadU32LE(base + 64u),
        };
        const uint32_t activeBgWords = valueStride / 4u;
        for (uint32_t w = activeBgWords; w < 3u; ++w) {
            if (bgRaw[w] != 0u) {
                return VdbStatus::InvalidBuffer;
            }
        }

        const uint32_t rootOffset     = VdbReadU32LE(base + 32u);
        const uint32_t rootCount      = VdbReadU32LE(base + 36u);
        const uint32_t internalOffset = VdbReadU32LE(base + 40u);
        const uint32_t internalCount  = VdbReadU32LE(base + 44u);
        const uint32_t leafOffset     = VdbReadU32LE(base + 48u);
        const uint32_t leafCount      = VdbReadU32LE(base + 52u);

        const uint32_t internalRecordBytes = GetVdbSnapshotInternalRecordBytes(valueType);
        const uint32_t leafRecordBytes     = GetVdbSnapshotLeafRecordBytes(valueType);

        std::vector<SectionSpan> spans;
        spans.reserve(3u);
        if (!ValidateSection(rootOffset, rootCount, VDB_SNAPSHOT_ROOT_ENTRY_BYTES, totalSize, spans) ||
            !ValidateSection(internalOffset, internalCount, internalRecordBytes, totalSize, spans) ||
            !ValidateSection(leafOffset, leafCount, leafRecordBytes, totalSize, spans)) {
            return VdbStatus::InvalidBuffer;
        }

        std::sort(spans.begin(), spans.end(), [](const SectionSpan &a, const SectionSpan &b) {
            return a.start < b.start;
        });

        uint32_t gapStart = VDB_SNAPSHOT_HEADER_BYTES;
        for (const SectionSpan &span : spans) {
            if (span.start < gapStart) {
                return VdbStatus::InvalidBuffer;
            }
            if (span.start > gapStart && !AreBytesZero(base + gapStart, span.start - gapStart)) {
                return VdbStatus::InvalidBuffer;
            }
            gapStart = span.end;
        }
        if (gapStart < totalSize && !AreBytesZero(base + gapStart, totalSize - gapStart)) {
            return VdbStatus::InvalidBuffer;
        }

        std::vector<uint8_t> seenInternals(internalCount, 0u);
        uint32_t             referencedInternals = 0u;
        VdbCoord             prevKey{};

        for (uint32_t r = 0u; r < rootCount; ++r) {
            const uint32_t rootBase = rootOffset + r * VDB_SNAPSHOT_ROOT_ENTRY_BYTES;
            const VdbCoord key{
                VdbReadI32LE(base + rootBase + 0u),
                VdbReadI32LE(base + rootBase + 4u),
                VdbReadI32LE(base + rootBase + 8u),
            };
            if (key.x < VDB_ROOT_BLOCK_MIN || key.x > VDB_ROOT_BLOCK_MAX ||
                key.y < VDB_ROOT_BLOCK_MIN || key.y > VDB_ROOT_BLOCK_MAX ||
                key.z < VDB_ROOT_BLOCK_MIN || key.z > VDB_ROOT_BLOCK_MAX) {
                return VdbStatus::InvalidBuffer;
            }
            if (r > 0u && !(prevKey < key)) {
                return VdbStatus::InvalidBuffer;
            }
            prevKey = key;

            const uint32_t rootFlags  = VdbReadU32LE(base + rootBase + 12u);
            const uint32_t childIndex = VdbReadU32LE(base + rootBase + 16u);
            if ((rootFlags & ~(VDB_SNAPSHOT_ROOT_FLAG_IS_CHILD | VDB_SNAPSHOT_ROOT_FLAG_TILE_ACTIVE)) != 0u) {
                return VdbStatus::InvalidBuffer;
            }

            if ((rootFlags & VDB_SNAPSHOT_ROOT_FLAG_IS_CHILD) != 0u) {
                if ((rootFlags & VDB_SNAPSHOT_ROOT_FLAG_TILE_ACTIVE) != 0u ||
                    childIndex >= internalCount ||
                    seenInternals[childIndex] != 0u ||
                    !AreBytesZero(base + rootBase + 20u, 12u)) {
                    return VdbStatus::InvalidBuffer;
                }
                seenInternals[childIndex] = 1u;
                ++referencedInternals;
            } else {
                if (childIndex != 0u) {
                    return VdbStatus::InvalidBuffer;
                }
                for (uint32_t w = activeBgWords; w < 3u; ++w) {
                    if (VdbReadU32LE(base + rootBase + 20u + w * 4u) != 0u) {
                        return VdbStatus::InvalidBuffer;
                    }
                }
            }
        }
        if (referencedInternals != internalCount) {
            return VdbStatus::InvalidBuffer;
        }

        std::vector<uint8_t> seenLeaves(leafCount, 0u);
        uint32_t             referencedLeaves = 0u;

        for (uint32_t i = 0u; i < internalCount; ++i) {
            const uint32_t internalBase = internalOffset + i * internalRecordBytes;

            uint32_t childWords[VDB_SNAPSHOT_MASK_WORDS]  = {};
            uint32_t activeWords[VDB_SNAPSHOT_MASK_WORDS] = {};
            for (uint32_t w = 0u; w < VDB_SNAPSHOT_MASK_WORDS; ++w) {
                childWords[w]  = VdbReadU32LE(base + internalBase + VDB_SNAPSHOT_INTERNAL_CHILD_OFFSET + w * 4u);
                activeWords[w] = VdbReadU32LE(base + internalBase + VDB_SNAPSHOT_INTERNAL_ACTIVE_OFFSET + w * 4u);
                if ((childWords[w] & activeWords[w]) != 0u) {
                    return VdbStatus::InvalidBuffer;
                }
            }

            for (uint32_t slot = 0u; slot < VDB_INTERNAL_SLOTS; ++slot) {
                const bool     hasChild  = (childWords[slot >> 5u] & (1u << (slot & 31u))) != 0u;
                const uint32_t leafIndex = VdbReadU32LE(base + internalBase + VDB_SNAPSHOT_INTERNAL_INDEX_OFFSET + slot * 4u);
                const uint32_t valOff    = internalBase + VDB_SNAPSHOT_INTERNAL_VALUE_OFFSET + slot * valueStride;

                if (hasChild) {
                    if (leafIndex >= leafCount || seenLeaves[leafIndex] != 0u || !AreBytesZero(base + valOff, valueStride)) {
                        return VdbStatus::InvalidBuffer;
                    }
                    seenLeaves[leafIndex] = 1u;
                    ++referencedLeaves;
                } else {
                    if (leafIndex != 0u) {
                        return VdbStatus::InvalidBuffer;
                    }
                }
            }
        }
        if (referencedLeaves != leafCount) {
            return VdbStatus::InvalidBuffer;
        }

        VdbSnapshotHeader header;
        header.magic                 = magic;
        header.version               = version;
        header.topologyProfile       = profile;
        header.valueType             = valueType;
        header.valueStride           = valueStride;
        header.flags                 = flags;
        header.totalSize             = totalSize;
        header.rootSectionOffset     = rootOffset;
        header.rootCount             = rootCount;
        header.internalSectionOffset = internalOffset;
        header.internalCount         = internalCount;
        header.leafSectionOffset     = leafOffset;
        header.leafCount             = leafCount;
        header.backgroundRaw[0]      = bgRaw[0];
        header.backgroundRaw[1]      = bgRaw[1];
        header.backgroundRaw[2]      = bgRaw[2];
        outHeader                    = header;
        return VdbStatus::Ok;
    }

    bool FindVdbSnapshotRootEntry(std::span<const uint8_t> bytes,
                                  const VdbSnapshotHeader &header,
                                  const VdbCoord          &rootBlock,
                                  uint32_t                &outRootByteOffset) noexcept
    {
        if (header.rootCount == 0u) {
            return false;
        }
        const uint8_t *base = bytes.data();
        uint32_t       lo   = 0u;
        uint32_t       hi   = header.rootCount;
        while (lo < hi) {
            const uint32_t mid      = lo + (hi - lo) / 2u;
            const uint32_t entryOff = header.rootSectionOffset + mid * VDB_SNAPSHOT_ROOT_ENTRY_BYTES;
            const VdbCoord key{
                VdbReadI32LE(base + entryOff + 0u),
                VdbReadI32LE(base + entryOff + 4u),
                VdbReadI32LE(base + entryOff + 8u),
            };
            if (key == rootBlock) {
                outRootByteOffset = entryOff;
                return true;
            }
            if (key < rootBlock) {
                lo = mid + 1u;
            } else {
                hi = mid;
            }
        }
        return false;
    }

} // namespace sky
