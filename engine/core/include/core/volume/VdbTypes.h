//
// Created on 2026/12/20.
//

#pragma once

#include <core/math/Vector3.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>

namespace sky {

    // Compact64 VDB-style topology constants: Root(64^3) -> Internal(8^3) -> Leaf(8^3).
    inline constexpr uint32_t VDB_LEAF_LOG2         = 3u;
    inline constexpr uint32_t VDB_LEAF_DIM          = 1u << VDB_LEAF_LOG2;
    inline constexpr uint32_t VDB_LEAF_VOXEL_COUNT  = VDB_LEAF_DIM * VDB_LEAF_DIM * VDB_LEAF_DIM;
    inline constexpr uint32_t VDB_INTERNAL_LOG2     = 3u;
    inline constexpr uint32_t VDB_INTERNAL_DIM      = 1u << VDB_INTERNAL_LOG2;
    inline constexpr uint32_t VDB_INTERNAL_SLOTS    = VDB_INTERNAL_DIM * VDB_INTERNAL_DIM * VDB_INTERNAL_DIM;
    inline constexpr uint32_t VDB_ROOT_LOG2         = VDB_LEAF_LOG2 + VDB_INTERNAL_LOG2;
    inline constexpr uint32_t VDB_ROOT_DIM          = 1u << VDB_ROOT_LOG2;
    inline constexpr uint64_t VDB_ROOT_VOXEL_COUNT  =
        static_cast<uint64_t>(VDB_ROOT_DIM) * VDB_ROOT_DIM * VDB_ROOT_DIM;

    inline constexpr int64_t VDB_COORD_MIN           = static_cast<int64_t>(std::numeric_limits<int32_t>::min());
    inline constexpr int64_t VDB_COORD_MAX_EXCLUSIVE = static_cast<int64_t>(std::numeric_limits<int32_t>::max()) + 1;
    inline constexpr int32_t VDB_ROOT_BLOCK_MIN      = -(int32_t{1} << (31u - VDB_ROOT_LOG2));
    inline constexpr int32_t VDB_ROOT_BLOCK_MAX      = (int32_t{1} << (31u - VDB_ROOT_LOG2)) - 1;

    enum class VdbStatus : uint8_t {
        Ok = 0,
        InvalidRange,
        LimitExceeded,
        Overflow,
        UnsupportedType,
        UnsupportedFormat,
        InvalidBuffer,
        RevisionExhausted,
        END,
    };

    enum class VdbTopologyProfile : uint32_t {
        Compact64 = 0,
        END,
    };

    enum class VdbValueType : uint32_t {
        Float32 = 0,
        Int32,
        Uint32,
        Float32x3,
        END,
    };

    struct VdbCoord {
        int32_t x = 0;
        int32_t y = 0;
        int32_t z = 0;

        constexpr bool operator==(const VdbCoord &rhs) const noexcept
        {
            return x == rhs.x && y == rhs.y && z == rhs.z;
        }

        constexpr bool operator!=(const VdbCoord &rhs) const noexcept
        {
            return !(*this == rhs);
        }

        constexpr bool operator<(const VdbCoord &rhs) const noexcept
        {
            if (x != rhs.x) {
                return x < rhs.x;
            }
            if (y != rhs.y) {
                return y < rhs.y;
            }
            return z < rhs.z;
        }
    };

    struct VdbCoordHash {
        size_t operator()(const VdbCoord &c) const noexcept
        {
            uint64_t h = static_cast<uint64_t>(static_cast<uint32_t>(c.x)) * 0x9E3779B185EBCA87ull;
            h ^= static_cast<uint64_t>(static_cast<uint32_t>(c.y)) * 0xC2B2AE3D27D4EB4Full;
            h ^= static_cast<uint64_t>(static_cast<uint32_t>(c.z)) * 0x165667B19E3779F9ull;
            h ^= h >> 30u;
            h *= 0xBF58476D1CE4E5B9ull;
            h ^= h >> 27u;
            h *= 0x94D049BB133111EBull;
            h ^= h >> 31u;
            return static_cast<size_t>(h);
        }
    };

    // Half-open index-space box [min, maxExclusive); endpoints reach INT32_MAX + 1.
    struct VdbIndexBox {
        int64_t minX = 0;
        int64_t minY = 0;
        int64_t minZ = 0;
        int64_t maxX = 0;
        int64_t maxY = 0;
        int64_t maxZ = 0;

        constexpr bool IsEmpty() const noexcept
        {
            return minX == maxX || minY == maxY || minZ == maxZ;
        }

        constexpr bool operator==(const VdbIndexBox &rhs) const noexcept
        {
            return minX == rhs.minX && minY == rhs.minY && minZ == rhs.minZ &&
                   maxX == rhs.maxX && maxY == rhs.maxY && maxZ == rhs.maxZ;
        }

        constexpr bool operator!=(const VdbIndexBox &rhs) const noexcept
        {
            return !(*this == rhs);
        }
    };

    struct VdbEditBudget {
        uint64_t maxNewRootEntries   = std::numeric_limits<uint64_t>::max();
        uint64_t maxNewInternalNodes = std::numeric_limits<uint64_t>::max();
        uint64_t maxNewLeafNodes     = std::numeric_limits<uint64_t>::max();
        uint64_t maxTotalNewNodes    = std::numeric_limits<uint64_t>::max();
    };

    struct VdbAddress {
        VdbCoord rootBlock;
        uint32_t internalSlot = 0;
        uint32_t leafVoxel    = 0;
    };

    template <typename T>
    struct VdbSample {
        T    value{};
        bool active = false;
    };

    template <typename T>
    struct VdbRegion {
        VdbIndexBox bounds;
        T           value{};
        bool        active = false;
        bool        isTile = false;
    };

    struct VdbTreeMemoryUsage {
        uint64_t rootTileCount         = 0;
        uint64_t internalNodeCount     = 0;
        uint64_t leafNodeCount         = 0;
        uint64_t nodePayloadBytes      = 0;
        uint64_t rootTableOverheadBytes = 0;
    };

    // Lossless equality traits for pruning; never memcmp arbitrary user structs with padding.
    template <typename T, typename Enable = void>
    struct VdbValueTraits {
        static bool EqualForPrune(const T &lhs, const T &rhs) noexcept
        {
            return lhs == rhs;
        }
    };

    template <>
    struct VdbValueTraits<float> {
        static bool EqualForPrune(float lhs, float rhs) noexcept
        {
            return std::bit_cast<uint32_t>(lhs) == std::bit_cast<uint32_t>(rhs);
        }
    };

    template <>
    struct VdbValueTraits<double> {
        static bool EqualForPrune(double lhs, double rhs) noexcept
        {
            return std::bit_cast<uint64_t>(lhs) == std::bit_cast<uint64_t>(rhs);
        }
    };

    template <>
    struct VdbValueTraits<Vector3> {
        static bool EqualForPrune(const Vector3 &lhs, const Vector3 &rhs) noexcept
        {
            return VdbValueTraits<float>::EqualForPrune(lhs.x, rhs.x) &&
                   VdbValueTraits<float>::EqualForPrune(lhs.y, rhs.y) &&
                   VdbValueTraits<float>::EqualForPrune(lhs.z, rhs.z);
        }
    };

    // Checked external enum decoders; reject END and out-of-range inputs before narrowing.
    bool TryDecodeVdbStatus(uint64_t rawValue, VdbStatus &outStatus) noexcept;
    bool TryDecodeVdbTopologyProfile(uint64_t rawValue, VdbTopologyProfile &outProfile) noexcept;
    bool TryDecodeVdbValueType(uint64_t rawValue, VdbValueType &outType) noexcept;
    uint32_t GetVdbValueStride(VdbValueType valueType) noexcept;

    // Checked arithmetic helpers; preserve out on overflow.
    bool TryCheckedAddU64(uint64_t a, uint64_t b, uint64_t &out) noexcept;
    bool TryCheckedMulU64(uint64_t a, uint64_t b, uint64_t &out) noexcept;
    bool TryCheckedAddU32(uint32_t a, uint32_t b, uint32_t &out) noexcept;
    bool TryCheckedMulU32(uint32_t a, uint32_t b, uint32_t &out) noexcept;

    // Checked coordinate and box helpers using mathematical floor division for negatives.
    int64_t    VdbFloorDivPow2(int64_t value, uint32_t shift) noexcept;
    VdbCoord   VdbLeafOrigin(const VdbCoord &coord) noexcept;
    VdbCoord   VdbRootOrigin(const VdbCoord &coord) noexcept;
    VdbAddress VdbDecomposeCoord(const VdbCoord &coord) noexcept;
    bool       TryOffsetVdbCoord(const VdbCoord &base, int64_t dx, int64_t dy, int64_t dz, VdbCoord &out) noexcept;
    VdbStatus  ValidateVdbIndexBox(const VdbIndexBox &box) noexcept;
    VdbStatus  TryGetVdbIndexBoxVolume(const VdbIndexBox &box, uint64_t &outVolume) noexcept;

    constexpr uint32_t VdbLocalLinearIndex(uint32_t x, uint32_t y, uint32_t z) noexcept
    {
        return x + VDB_LEAF_DIM * (y + VDB_LEAF_DIM * z);
    }

} // namespace sky
