//
// Created on 2026/12/20.
//

#include <core/volume/VdbTypes.h>

namespace sky {

    bool TryDecodeVdbStatus(uint64_t rawValue, VdbStatus &outStatus) noexcept
    {
        if (rawValue >= static_cast<uint64_t>(VdbStatus::END)) {
            return false;
        }
        outStatus = static_cast<VdbStatus>(rawValue);
        return true;
    }

    bool TryDecodeVdbTopologyProfile(uint64_t rawValue, VdbTopologyProfile &outProfile) noexcept
    {
        if (rawValue >= static_cast<uint64_t>(VdbTopologyProfile::END)) {
            return false;
        }
        outProfile = static_cast<VdbTopologyProfile>(rawValue);
        return true;
    }

    bool TryDecodeVdbValueType(uint64_t rawValue, VdbValueType &outType) noexcept
    {
        if (rawValue >= static_cast<uint64_t>(VdbValueType::END)) {
            return false;
        }
        outType = static_cast<VdbValueType>(rawValue);
        return true;
    }

    uint32_t GetVdbValueStride(VdbValueType valueType) noexcept
    {
        switch (valueType) {
        case VdbValueType::Float32:
        case VdbValueType::Int32:
        case VdbValueType::Uint32:
            return 4u;
        case VdbValueType::Float32x3:
            return 12u;
        case VdbValueType::END:
        default:
            return 0u;
        }
    }

    bool TryCheckedAddU64(uint64_t a, uint64_t b, uint64_t &out) noexcept
    {
        if (b > std::numeric_limits<uint64_t>::max() - a) {
            return false;
        }
        out = a + b;
        return true;
    }

    bool TryCheckedMulU64(uint64_t a, uint64_t b, uint64_t &out) noexcept
    {
        if (a != 0u && b > std::numeric_limits<uint64_t>::max() / a) {
            return false;
        }
        out = a * b;
        return true;
    }

    bool TryCheckedAddU32(uint32_t a, uint32_t b, uint32_t &out) noexcept
    {
        if (b > std::numeric_limits<uint32_t>::max() - a) {
            return false;
        }
        out = a + b;
        return true;
    }

    bool TryCheckedMulU32(uint32_t a, uint32_t b, uint32_t &out) noexcept
    {
        if (a != 0u && b > std::numeric_limits<uint32_t>::max() / a) {
            return false;
        }
        out = a * b;
        return true;
    }

    int64_t VdbFloorDivPow2(int64_t value, uint32_t shift) noexcept
    {
        const uint64_t divisor = uint64_t{1} << shift;
        if (value >= 0) {
            return static_cast<int64_t>(static_cast<uint64_t>(value) / divisor);
        }
        // Compute magnitude without negating INT64_MIN.
        const uint64_t mag = static_cast<uint64_t>(-(value + 1)) + 1u;
        const uint64_t q   = (mag + (divisor - 1u)) / divisor;
        return -static_cast<int64_t>(q);
    }

    VdbCoord VdbLeafOrigin(const VdbCoord &coord) noexcept
    {
        return VdbCoord{
            static_cast<int32_t>(VdbFloorDivPow2(coord.x, VDB_LEAF_LOG2) * static_cast<int64_t>(VDB_LEAF_DIM)),
            static_cast<int32_t>(VdbFloorDivPow2(coord.y, VDB_LEAF_LOG2) * static_cast<int64_t>(VDB_LEAF_DIM)),
            static_cast<int32_t>(VdbFloorDivPow2(coord.z, VDB_LEAF_LOG2) * static_cast<int64_t>(VDB_LEAF_DIM)),
        };
    }

    VdbCoord VdbRootOrigin(const VdbCoord &coord) noexcept
    {
        return VdbCoord{
            static_cast<int32_t>(VdbFloorDivPow2(coord.x, VDB_ROOT_LOG2) * static_cast<int64_t>(VDB_ROOT_DIM)),
            static_cast<int32_t>(VdbFloorDivPow2(coord.y, VDB_ROOT_LOG2) * static_cast<int64_t>(VDB_ROOT_DIM)),
            static_cast<int32_t>(VdbFloorDivPow2(coord.z, VDB_ROOT_LOG2) * static_cast<int64_t>(VDB_ROOT_DIM)),
        };
    }

    VdbAddress VdbDecomposeCoord(const VdbCoord &coord) noexcept
    {
        const int64_t rx = VdbFloorDivPow2(coord.x, VDB_ROOT_LOG2);
        const int64_t ry = VdbFloorDivPow2(coord.y, VDB_ROOT_LOG2);
        const int64_t rz = VdbFloorDivPow2(coord.z, VDB_ROOT_LOG2);

        const uint32_t inRootX = static_cast<uint32_t>(static_cast<int64_t>(coord.x) - rx * static_cast<int64_t>(VDB_ROOT_DIM));
        const uint32_t inRootY = static_cast<uint32_t>(static_cast<int64_t>(coord.y) - ry * static_cast<int64_t>(VDB_ROOT_DIM));
        const uint32_t inRootZ = static_cast<uint32_t>(static_cast<int64_t>(coord.z) - rz * static_cast<int64_t>(VDB_ROOT_DIM));

        const uint32_t ix = inRootX >> VDB_LEAF_LOG2;
        const uint32_t iy = inRootY >> VDB_LEAF_LOG2;
        const uint32_t iz = inRootZ >> VDB_LEAF_LOG2;

        const uint32_t lx = inRootX & (VDB_LEAF_DIM - 1u);
        const uint32_t ly = inRootY & (VDB_LEAF_DIM - 1u);
        const uint32_t lz = inRootZ & (VDB_LEAF_DIM - 1u);

        return VdbAddress{
            VdbCoord{static_cast<int32_t>(rx), static_cast<int32_t>(ry), static_cast<int32_t>(rz)},
            VdbLocalLinearIndex(ix, iy, iz),
            VdbLocalLinearIndex(lx, ly, lz),
        };
    }

    bool TryOffsetVdbCoord(const VdbCoord &base, int64_t dx, int64_t dy, int64_t dz, VdbCoord &out) noexcept
    {
        const int64_t bx = static_cast<int64_t>(base.x);
        const int64_t by = static_cast<int64_t>(base.y);
        const int64_t bz = static_cast<int64_t>(base.z);

        const int64_t maxCoord = VDB_COORD_MAX_EXCLUSIVE - 1;
        if (dx < VDB_COORD_MIN - bx || dx > maxCoord - bx ||
            dy < VDB_COORD_MIN - by || dy > maxCoord - by ||
            dz < VDB_COORD_MIN - bz || dz > maxCoord - bz) {
            return false;
        }
        out = VdbCoord{
            static_cast<int32_t>(bx + dx),
            static_cast<int32_t>(by + dy),
            static_cast<int32_t>(bz + dz),
        };
        return true;
    }

    VdbStatus ValidateVdbIndexBox(const VdbIndexBox &box) noexcept
    {
        if (box.minX < VDB_COORD_MIN || box.maxX > VDB_COORD_MAX_EXCLUSIVE || box.minX > box.maxX ||
            box.minY < VDB_COORD_MIN || box.maxY > VDB_COORD_MAX_EXCLUSIVE || box.minY > box.maxY ||
            box.minZ < VDB_COORD_MIN || box.maxZ > VDB_COORD_MAX_EXCLUSIVE || box.minZ > box.maxZ) {
            return VdbStatus::InvalidRange;
        }
        return VdbStatus::Ok;
    }

    VdbStatus TryGetVdbIndexBoxVolume(const VdbIndexBox &box, uint64_t &outVolume) noexcept
    {
        if (ValidateVdbIndexBox(box) != VdbStatus::Ok) {
            return VdbStatus::InvalidRange;
        }
        if (box.IsEmpty()) {
            outVolume = 0u;
            return VdbStatus::Ok;
        }
        const uint64_t extentX = static_cast<uint64_t>(box.maxX - box.minX);
        const uint64_t extentY = static_cast<uint64_t>(box.maxY - box.minY);
        const uint64_t extentZ = static_cast<uint64_t>(box.maxZ - box.minZ);
        uint64_t       xy      = 0u;
        uint64_t       xyz     = 0u;
        if (!TryCheckedMulU64(extentX, extentY, xy) || !TryCheckedMulU64(xy, extentZ, xyz)) {
            return VdbStatus::Overflow;
        }
        outVolume = xyz;
        return VdbStatus::Ok;
    }

} // namespace sky
