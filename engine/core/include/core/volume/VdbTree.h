//
// Created on 2026/12/20.
//

#pragma once

#include <core/volume/VdbTypes.h>

#include <algorithm>
#include <array>
#include <bitset>
#include <memory>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace sky {

    template <typename T>
    class VdbReadAccessor;

    namespace detail {
        struct VdbTreeSnapshotAccess;
        struct VdbTreeTestAccess;
    } // namespace detail

    // Editable CPU sparse voxel container with single-owner Compact64 topology.
    template <typename T>
    class VdbTree {
        static_assert(std::is_default_constructible_v<T>, "VdbTree value type must be default constructible");
        static_assert(std::is_copy_constructible_v<T>, "VdbTree value type must be copy constructible");
        static_assert(std::is_copy_assignable_v<T>, "VdbTree value type must be copy assignable");
        static_assert(std::is_trivially_destructible_v<T>, "VdbTree value type must be trivially destructible");

    public:
        using ValueType = T;

        explicit VdbTree(const T &inBackground = T{})
            : background(inBackground)
        {
        }

        ~VdbTree() = default;

        VdbTree(const VdbTree &)            = delete;
        VdbTree &operator=(const VdbTree &) = delete;
        VdbTree(VdbTree &&)                 = delete;
        VdbTree &operator=(VdbTree &&)      = delete;

        const T &GetBackground() const noexcept
        {
            return background;
        }

        uint64_t GetRevision() const noexcept
        {
            return revision;
        }

        void SetEditBudget(const VdbEditBudget &inBudget) noexcept
        {
            editBudget = inBudget;
        }

        const VdbEditBudget &GetEditBudget() const noexcept
        {
            return editBudget;
        }

        bool IsEmpty() const noexcept
        {
            return roots.empty();
        }

        VdbSample<T> Read(const VdbCoord &coord) const noexcept
        {
            const VdbAddress addr = VdbDecomposeCoord(coord);
            const auto       it   = roots.find(addr.rootBlock);
            if (it == roots.end()) {
                return VdbSample<T>{background, false};
            }
            const RootEntry &entry = it->second;
            if (!entry.isChild) {
                return VdbSample<T>{entry.tileValue, entry.tileActive};
            }
            const InternalNode &internal = *entry.child;
            if (!internal.childMask.test(addr.internalSlot)) {
                return VdbSample<T>{internal.tileValues[addr.internalSlot], internal.tileActiveMask.test(addr.internalSlot)};
            }
            const LeafNode &leaf = *internal.children[addr.internalSlot];
            return VdbSample<T>{leaf.values[addr.leafVoxel], leaf.activeMask.test(addr.leafVoxel)};
        }

        VdbStatus SetVoxel(const VdbCoord &coord, const T &value, bool active)
        {
            if (revision == std::numeric_limits<uint64_t>::max()) {
                return VdbStatus::RevisionExhausted;
            }
            const VdbAddress addr = VdbDecomposeCoord(coord);
            auto             it   = roots.find(addr.rootBlock);
            if (it == roots.end()) {
                if (!active && VdbValueTraits<T>::EqualForPrune(value, background)) {
                    ++revision;
                    return VdbStatus::Ok;
                }
                auto internal = CreateUniformInternal(background, false);
                auto leaf     = CreateUniformLeaf(background, false);
                leaf->values[addr.leafVoxel] = value;
                leaf->activeMask.set(addr.leafVoxel, active);
                AttachLeaf(*internal, addr.internalSlot, std::move(leaf));

                RootEntry entry;
                entry.isChild = true;
                entry.child   = std::move(internal);
                roots.emplace(addr.rootBlock, std::move(entry));
                ++revision;
                return VdbStatus::Ok;
            }

            RootEntry &entry = it->second;
            if (!entry.isChild) {
                if (entry.tileActive == active && VdbValueTraits<T>::EqualForPrune(entry.tileValue, value)) {
                    ++revision;
                    return VdbStatus::Ok;
                }
                const T    inheritedValue  = entry.tileValue;
                const bool inheritedActive = entry.tileActive;
                auto       internal        = CreateUniformInternal(inheritedValue, inheritedActive);
                auto       leaf            = CreateUniformLeaf(inheritedValue, inheritedActive);
                leaf->values[addr.leafVoxel] = value;
                leaf->activeMask.set(addr.leafVoxel, active);
                AttachLeaf(*internal, addr.internalSlot, std::move(leaf));

                entry.isChild    = true;
                entry.tileActive = false;
                entry.tileValue  = T{};
                entry.child      = std::move(internal);
                ++revision;
                return VdbStatus::Ok;
            }

            InternalNode &internal = *entry.child;
            if (!internal.childMask.test(addr.internalSlot)) {
                const bool slotActive = internal.tileActiveMask.test(addr.internalSlot);
                const T   &slotValue  = internal.tileValues[addr.internalSlot];
                if (slotActive == active && VdbValueTraits<T>::EqualForPrune(slotValue, value)) {
                    ++revision;
                    return VdbStatus::Ok;
                }
                auto leaf = CreateUniformLeaf(slotValue, slotActive);
                leaf->values[addr.leafVoxel] = value;
                leaf->activeMask.set(addr.leafVoxel, active);
                AttachLeaf(internal, addr.internalSlot, std::move(leaf));
                ++revision;
                return VdbStatus::Ok;
            }

            LeafNode &leaf = *internal.children[addr.internalSlot];
            leaf.values[addr.leafVoxel] = value;
            leaf.activeMask.set(addr.leafVoxel, active);
            ++revision;
            return VdbStatus::Ok;
        }

        VdbStatus SetActive(const VdbCoord &coord, bool active)
        {
            if (revision == std::numeric_limits<uint64_t>::max()) {
                return VdbStatus::RevisionExhausted;
            }
            const VdbSample<T> current = Read(coord);
            if (current.active == active) {
                ++revision;
                return VdbStatus::Ok;
            }
            return SetVoxel(coord, current.value, active);
        }

        VdbStatus ResetVoxel(const VdbCoord &coord)
        {
            return SetVoxel(coord, background, false);
        }

        VdbStatus Clear()
        {
            if (revision == std::numeric_limits<uint64_t>::max()) {
                return VdbStatus::RevisionExhausted;
            }
            roots.clear();
            ++revision;
            return VdbStatus::Ok;
        }

        VdbStatus Fill(const VdbIndexBox &box, const T &value, bool active)
        {
            return Fill(box, value, active, editBudget);
        }

        VdbStatus Fill(const VdbIndexBox &box, const T &value, bool active, const VdbEditBudget &budget)
        {
            if (ValidateVdbIndexBox(box) != VdbStatus::Ok) {
                return VdbStatus::InvalidRange;
            }
            if (box.IsEmpty()) {
                return VdbStatus::Ok;
            }
            if (revision == std::numeric_limits<uint64_t>::max()) {
                return VdbStatus::RevisionExhausted;
            }

            const bool isBackgroundClear = !active && VdbValueTraits<T>::EqualForPrune(value, background);
            if (isBackgroundClear) {
                return FillBackgroundClear(box, budget);
            }
            return FillGeneral(box, value, active, budget);
        }

        VdbStatus Prune()
        {
            if (revision == std::numeric_limits<uint64_t>::max()) {
                return VdbStatus::RevisionExhausted;
            }

            for (auto it = roots.begin(); it != roots.end();) {
                RootEntry &entry = it->second;
                if (entry.isChild) {
                    InternalNode &internal = *entry.child;
                    for (uint32_t slot = 0u; slot < VDB_INTERNAL_SLOTS; ++slot) {
                        if (!internal.childMask.test(slot)) {
                            continue;
                        }
                        const LeafNode &leaf = *internal.children[slot];
                        if (IsLeafUniform(leaf)) {
                            const bool uniformActive = leaf.activeMask.test(0u);
                            const T    uniformValue  = leaf.values[0u];
                            internal.children[slot].reset();
                            internal.childMask.reset(slot);
                            internal.tileActiveMask.set(slot, uniformActive);
                            internal.tileValues[slot] = uniformValue;
                        }
                    }

                    if (internal.childMask.none() && IsInternalUniform(internal)) {
                        const bool uniformActive = internal.tileActiveMask.test(0u);
                        const T    uniformValue  = internal.tileValues[0u];
                        entry.child.reset();
                        entry.isChild    = false;
                        entry.tileActive = uniformActive;
                        entry.tileValue  = uniformValue;
                    }
                }

                if (!entry.isChild && !entry.tileActive && VdbValueTraits<T>::EqualForPrune(entry.tileValue, background)) {
                    it = roots.erase(it);
                } else {
                    ++it;
                }
            }

            ++revision;
            return VdbStatus::Ok;
        }

        // Enumerates stored active tiles/voxels and inactive non-background regions; never expands implicit background.
        template <typename Visitor>
        void VisitStoredRegions(Visitor &&visitor) const
        {
            VisitRegionsImpl(std::forward<Visitor>(visitor), false);
        }

        // Enumerates active regions only; uniform active tiles are emitted as single regions without voxel expansion.
        template <typename Visitor>
        void VisitActiveRegions(Visitor &&visitor) const
        {
            VisitRegionsImpl(std::forward<Visitor>(visitor), true);
        }

        VdbStatus TryGetActiveVoxelCount(uint64_t &outCount) const noexcept
        {
            uint64_t total = 0u;
            for (const auto &[key, entry] : roots) {
                (void)key;
                if (!entry.isChild) {
                    if (entry.tileActive && !TryCheckedAddU64(total, VDB_ROOT_VOXEL_COUNT, total)) {
                        return VdbStatus::Overflow;
                    }
                    continue;
                }
                const InternalNode &internal = *entry.child;
                for (uint32_t slot = 0u; slot < VDB_INTERNAL_SLOTS; ++slot) {
                    if (!internal.childMask.test(slot)) {
                        if (internal.tileActiveMask.test(slot) && !TryCheckedAddU64(total, VDB_LEAF_VOXEL_COUNT, total)) {
                            return VdbStatus::Overflow;
                        }
                    } else {
                        const uint64_t leafActive = static_cast<uint64_t>(internal.children[slot]->activeMask.count());
                        if (leafActive != 0u && !TryCheckedAddU64(total, leafActive, total)) {
                            return VdbStatus::Overflow;
                        }
                    }
                }
            }
            outCount = total;
            return VdbStatus::Ok;
        }

        bool TryGetActiveBounds(VdbIndexBox &outBounds) const noexcept
        {
            bool        hasAny = false;
            VdbIndexBox acc{};

            auto expand = [&](int64_t x0, int64_t y0, int64_t z0, int64_t x1, int64_t y1, int64_t z1) noexcept {
                if (!hasAny) {
                    acc    = VdbIndexBox{x0, y0, z0, x1, y1, z1};
                    hasAny = true;
                } else {
                    acc.minX = std::min(acc.minX, x0);
                    acc.minY = std::min(acc.minY, y0);
                    acc.minZ = std::min(acc.minZ, z0);
                    acc.maxX = std::max(acc.maxX, x1);
                    acc.maxY = std::max(acc.maxY, y1);
                    acc.maxZ = std::max(acc.maxZ, z1);
                }
            };

            for (const auto &[key, entry] : roots) {
                const int64_t rx0 = static_cast<int64_t>(key.x) * static_cast<int64_t>(VDB_ROOT_DIM);
                const int64_t ry0 = static_cast<int64_t>(key.y) * static_cast<int64_t>(VDB_ROOT_DIM);
                const int64_t rz0 = static_cast<int64_t>(key.z) * static_cast<int64_t>(VDB_ROOT_DIM);

                if (!entry.isChild) {
                    if (entry.tileActive) {
                        expand(rx0, ry0, rz0, rx0 + VDB_ROOT_DIM, ry0 + VDB_ROOT_DIM, rz0 + VDB_ROOT_DIM);
                    }
                    continue;
                }

                const InternalNode &internal = *entry.child;
                for (uint32_t iz = 0u; iz < VDB_INTERNAL_DIM; ++iz) {
                    for (uint32_t iy = 0u; iy < VDB_INTERNAL_DIM; ++iy) {
                        for (uint32_t ix = 0u; ix < VDB_INTERNAL_DIM; ++ix) {
                            const uint32_t slot = VdbLocalLinearIndex(ix, iy, iz);
                            const int64_t  lx0  = rx0 + static_cast<int64_t>(ix * VDB_LEAF_DIM);
                            const int64_t  ly0  = ry0 + static_cast<int64_t>(iy * VDB_LEAF_DIM);
                            const int64_t  lz0  = rz0 + static_cast<int64_t>(iz * VDB_LEAF_DIM);

                            if (!internal.childMask.test(slot)) {
                                if (internal.tileActiveMask.test(slot)) {
                                    expand(lx0, ly0, lz0, lx0 + VDB_LEAF_DIM, ly0 + VDB_LEAF_DIM, lz0 + VDB_LEAF_DIM);
                                }
                                continue;
                            }

                            const LeafNode &leaf = *internal.children[slot];
                            if (leaf.activeMask.none()) {
                                continue;
                            }
                            for (uint32_t vz = 0u; vz < VDB_LEAF_DIM; ++vz) {
                                for (uint32_t vy = 0u; vy < VDB_LEAF_DIM; ++vy) {
                                    for (uint32_t vx = 0u; vx < VDB_LEAF_DIM; ++vx) {
                                        if (leaf.activeMask.test(VdbLocalLinearIndex(vx, vy, vz))) {
                                            const int64_t px = lx0 + static_cast<int64_t>(vx);
                                            const int64_t py = ly0 + static_cast<int64_t>(vy);
                                            const int64_t pz = lz0 + static_cast<int64_t>(vz);
                                            expand(px, py, pz, px + 1, py + 1, pz + 1);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            if (!hasAny) {
                return false;
            }
            outBounds = acc;
            return true;
        }

        VdbTreeMemoryUsage GetMemoryUsage() const noexcept
        {
            VdbTreeMemoryUsage usage;
            for (const auto &[key, entry] : roots) {
                (void)key;
                if (!entry.isChild) {
                    ++usage.rootTileCount;
                    continue;
                }
                ++usage.internalNodeCount;
                usage.leafNodeCount += static_cast<uint64_t>(entry.child->childMask.count());
            }

            usage.nodePayloadBytes =
                static_cast<uint64_t>(roots.size()) * sizeof(RootEntry) +
                usage.internalNodeCount * sizeof(InternalNode) +
                usage.leafNodeCount * sizeof(LeafNode);
            usage.rootTableOverheadBytes =
                static_cast<uint64_t>(roots.bucket_count()) * sizeof(void *) +
                static_cast<uint64_t>(roots.size()) * (sizeof(VdbCoord) + sizeof(void *) * 2u);
            return usage;
        }

    private:
        friend class VdbReadAccessor<T>;
        friend struct detail::VdbTreeSnapshotAccess;
        friend struct detail::VdbTreeTestAccess;

        struct LeafNode {
            std::array<T, VDB_LEAF_VOXEL_COUNT> values{};
            std::bitset<VDB_LEAF_VOXEL_COUNT>   activeMask;
        };

        struct InternalNode {
            // Invariant: childMask[s] == 1 implies tileActiveMask[s] == 0 and children[s] != nullptr.
            std::bitset<VDB_INTERNAL_SLOTS>                    childMask;
            std::bitset<VDB_INTERNAL_SLOTS>                    tileActiveMask;
            std::array<std::unique_ptr<LeafNode>, VDB_INTERNAL_SLOTS> children;
            std::array<T, VDB_INTERNAL_SLOTS>                  tileValues{};
        };

        struct RootEntry {
            bool                          isChild    = false;
            bool                          tileActive = false;
            T                             tileValue{};
            std::unique_ptr<InternalNode> child;
        };

        struct GrowthCount {
            uint64_t newRoots     = 0u;
            uint64_t newInternals = 0u;
            uint64_t newLeaves    = 0u;
        };

        static bool ExceedsBudget(const GrowthCount &g, const VdbEditBudget &budget) noexcept
        {
            if (g.newRoots > budget.maxNewRootEntries ||
                g.newInternals > budget.maxNewInternalNodes ||
                g.newLeaves > budget.maxNewLeafNodes) {
                return true;
            }
            uint64_t total = 0u;
            if (!TryCheckedAddU64(g.newRoots, g.newInternals, total) ||
                !TryCheckedAddU64(total, g.newLeaves, total)) {
                return true;
            }
            return total > budget.maxTotalNewNodes;
        }

        static std::unique_ptr<LeafNode> CreateUniformLeaf(const T &value, bool active)
        {
            auto leaf = std::make_unique<LeafNode>();
            leaf->values.fill(value);
            if (active) {
                leaf->activeMask.set();
            }
            return leaf;
        }

        static std::unique_ptr<InternalNode> CreateUniformInternal(const T &value, bool active)
        {
            auto node = std::make_unique<InternalNode>();
            node->tileValues.fill(value);
            if (active) {
                node->tileActiveMask.set();
            }
            return node;
        }

        static void AttachLeaf(InternalNode &internal, uint32_t slot, std::unique_ptr<LeafNode> leaf) noexcept
        {
            internal.childMask.set(slot);
            internal.tileActiveMask.reset(slot);
            internal.tileValues[slot] = T{};
            internal.children[slot]   = std::move(leaf);
        }

        static bool IsLeafUniform(const LeafNode &leaf) noexcept
        {
            if (!leaf.activeMask.all() && !leaf.activeMask.none()) {
                return false;
            }
            const T &first = leaf.values[0u];
            for (uint32_t i = 1u; i < VDB_LEAF_VOXEL_COUNT; ++i) {
                if (!VdbValueTraits<T>::EqualForPrune(leaf.values[i], first)) {
                    return false;
                }
            }
            return true;
        }

        static bool IsInternalUniform(const InternalNode &internal) noexcept
        {
            if (!internal.tileActiveMask.all() && !internal.tileActiveMask.none()) {
                return false;
            }
            const T &first = internal.tileValues[0u];
            for (uint32_t i = 1u; i < VDB_INTERNAL_SLOTS; ++i) {
                if (!VdbValueTraits<T>::EqualForPrune(internal.tileValues[i], first)) {
                    return false;
                }
            }
            return true;
        }

        static bool BoxIntersectsRoot(const VdbIndexBox &box, const VdbCoord &rootKey) noexcept
        {
            const int64_t rx0 = static_cast<int64_t>(rootKey.x) * static_cast<int64_t>(VDB_ROOT_DIM);
            const int64_t ry0 = static_cast<int64_t>(rootKey.y) * static_cast<int64_t>(VDB_ROOT_DIM);
            const int64_t rz0 = static_cast<int64_t>(rootKey.z) * static_cast<int64_t>(VDB_ROOT_DIM);
            return box.minX < rx0 + VDB_ROOT_DIM && box.maxX > rx0 &&
                   box.minY < ry0 + VDB_ROOT_DIM && box.maxY > ry0 &&
                   box.minZ < rz0 + VDB_ROOT_DIM && box.maxZ > rz0;
        }

        static uint64_t CountPartialSlotsInRoot(const VdbIndexBox &box, int64_t rx0, int64_t ry0, int64_t rz0) noexcept
        {
            const int64_t ox0 = std::max(box.minX, rx0) - rx0;
            const int64_t oy0 = std::max(box.minY, ry0) - ry0;
            const int64_t oz0 = std::max(box.minZ, rz0) - rz0;
            const int64_t ox1 = std::min(box.maxX, rx0 + static_cast<int64_t>(VDB_ROOT_DIM)) - rx0;
            const int64_t oy1 = std::min(box.maxY, ry0 + static_cast<int64_t>(VDB_ROOT_DIM)) - ry0;
            const int64_t oz1 = std::min(box.maxZ, rz0 + static_cast<int64_t>(VDB_ROOT_DIM)) - rz0;

            const uint32_t ix0 = static_cast<uint32_t>(ox0) >> VDB_LEAF_LOG2;
            const uint32_t iy0 = static_cast<uint32_t>(oy0) >> VDB_LEAF_LOG2;
            const uint32_t iz0 = static_cast<uint32_t>(oz0) >> VDB_LEAF_LOG2;
            const uint32_t ix1 = static_cast<uint32_t>(ox1 - 1) >> VDB_LEAF_LOG2;
            const uint32_t iy1 = static_cast<uint32_t>(oy1 - 1) >> VDB_LEAF_LOG2;
            const uint32_t iz1 = static_cast<uint32_t>(oz1 - 1) >> VDB_LEAF_LOG2;

            uint64_t partialSlots = 0u;
            for (uint32_t iz = iz0; iz <= iz1; ++iz) {
                const int64_t sz0 = static_cast<int64_t>(iz * VDB_LEAF_DIM);
                const int64_t sz1 = sz0 + static_cast<int64_t>(VDB_LEAF_DIM);
                const bool    fullZ = oz0 <= sz0 && oz1 >= sz1;
                for (uint32_t iy = iy0; iy <= iy1; ++iy) {
                    const int64_t sy0 = static_cast<int64_t>(iy * VDB_LEAF_DIM);
                    const int64_t sy1 = sy0 + static_cast<int64_t>(VDB_LEAF_DIM);
                    const bool    fullY = oy0 <= sy0 && oy1 >= sy1;
                    for (uint32_t ix = ix0; ix <= ix1; ++ix) {
                        const int64_t sx0 = static_cast<int64_t>(ix * VDB_LEAF_DIM);
                        const int64_t sx1 = sx0 + static_cast<int64_t>(VDB_LEAF_DIM);
                        if (!(fullZ && fullY && ox0 <= sx0 && ox1 >= sx1)) {
                            ++partialSlots;
                        }
                    }
                }
            }
            return partialSlots;
        }

        void TallyRootGrowth(const VdbIndexBox &box,
                             const VdbCoord    &rootKey,
                             const RootEntry   *existing,
                             const T           &value,
                             bool               active,
                             GrowthCount       &growth) const noexcept
        {
            const int64_t rx0 = static_cast<int64_t>(rootKey.x) * static_cast<int64_t>(VDB_ROOT_DIM);
            const int64_t ry0 = static_cast<int64_t>(rootKey.y) * static_cast<int64_t>(VDB_ROOT_DIM);
            const int64_t rz0 = static_cast<int64_t>(rootKey.z) * static_cast<int64_t>(VDB_ROOT_DIM);

            const bool fullRoot = box.minX <= rx0 && box.maxX >= rx0 + static_cast<int64_t>(VDB_ROOT_DIM) &&
                                  box.minY <= ry0 && box.maxY >= ry0 + static_cast<int64_t>(VDB_ROOT_DIM) &&
                                  box.minZ <= rz0 && box.maxZ >= rz0 + static_cast<int64_t>(VDB_ROOT_DIM);

            if (fullRoot) {
                if (existing == nullptr && (active || !VdbValueTraits<T>::EqualForPrune(value, background))) {
                    ++growth.newRoots;
                }
                return;
            }

            if (existing == nullptr) {
                if (!active && VdbValueTraits<T>::EqualForPrune(value, background)) {
                    return;
                }
                ++growth.newRoots;
                ++growth.newInternals;
                growth.newLeaves += CountPartialSlotsInRoot(box, rx0, ry0, rz0);
                return;
            }

            if (!existing->isChild) {
                if (existing->tileActive == active && VdbValueTraits<T>::EqualForPrune(existing->tileValue, value)) {
                    return;
                }
                ++growth.newInternals;
                growth.newLeaves += CountPartialSlotsInRoot(box, rx0, ry0, rz0);
                return;
            }

            const InternalNode &internal = *existing->child;
            const int64_t       ox0      = std::max(box.minX, rx0) - rx0;
            const int64_t       oy0      = std::max(box.minY, ry0) - ry0;
            const int64_t       oz0      = std::max(box.minZ, rz0) - rz0;
            const int64_t       ox1      = std::min(box.maxX, rx0 + static_cast<int64_t>(VDB_ROOT_DIM)) - rx0;
            const int64_t       oy1      = std::min(box.maxY, ry0 + static_cast<int64_t>(VDB_ROOT_DIM)) - ry0;
            const int64_t       oz1      = std::min(box.maxZ, rz0 + static_cast<int64_t>(VDB_ROOT_DIM)) - rz0;

            const uint32_t ix0 = static_cast<uint32_t>(ox0) >> VDB_LEAF_LOG2;
            const uint32_t iy0 = static_cast<uint32_t>(oy0) >> VDB_LEAF_LOG2;
            const uint32_t iz0 = static_cast<uint32_t>(oz0) >> VDB_LEAF_LOG2;
            const uint32_t ix1 = static_cast<uint32_t>(ox1 - 1) >> VDB_LEAF_LOG2;
            const uint32_t iy1 = static_cast<uint32_t>(oy1 - 1) >> VDB_LEAF_LOG2;
            const uint32_t iz1 = static_cast<uint32_t>(oz1 - 1) >> VDB_LEAF_LOG2;

            for (uint32_t iz = iz0; iz <= iz1; ++iz) {
                const int64_t sz0   = static_cast<int64_t>(iz * VDB_LEAF_DIM);
                const int64_t sz1   = sz0 + static_cast<int64_t>(VDB_LEAF_DIM);
                const bool    fullZ = oz0 <= sz0 && oz1 >= sz1;
                for (uint32_t iy = iy0; iy <= iy1; ++iy) {
                    const int64_t sy0   = static_cast<int64_t>(iy * VDB_LEAF_DIM);
                    const int64_t sy1   = sy0 + static_cast<int64_t>(VDB_LEAF_DIM);
                    const bool    fullY = oy0 <= sy0 && oy1 >= sy1;
                    for (uint32_t ix = ix0; ix <= ix1; ++ix) {
                        const int64_t sx0      = static_cast<int64_t>(ix * VDB_LEAF_DIM);
                        const int64_t sx1      = sx0 + static_cast<int64_t>(VDB_LEAF_DIM);
                        const bool    fullSlot = fullZ && fullY && ox0 <= sx0 && ox1 >= sx1;
                        if (fullSlot) {
                            continue;
                        }
                        const uint32_t slot = VdbLocalLinearIndex(ix, iy, iz);
                        if (internal.childMask.test(slot)) {
                            continue;
                        }
                        if (internal.tileActiveMask.test(slot) == active &&
                            VdbValueTraits<T>::EqualForPrune(internal.tileValues[slot], value)) {
                            continue;
                        }
                        ++growth.newLeaves;
                    }
                }
            }
        }

        void ApplyRootFill(const VdbIndexBox &box, const VdbCoord &rootKey, const T &value, bool active)
        {
            const int64_t rx0 = static_cast<int64_t>(rootKey.x) * static_cast<int64_t>(VDB_ROOT_DIM);
            const int64_t ry0 = static_cast<int64_t>(rootKey.y) * static_cast<int64_t>(VDB_ROOT_DIM);
            const int64_t rz0 = static_cast<int64_t>(rootKey.z) * static_cast<int64_t>(VDB_ROOT_DIM);

            const bool fullRoot = box.minX <= rx0 && box.maxX >= rx0 + static_cast<int64_t>(VDB_ROOT_DIM) &&
                                  box.minY <= ry0 && box.maxY >= ry0 + static_cast<int64_t>(VDB_ROOT_DIM) &&
                                  box.minZ <= rz0 && box.maxZ >= rz0 + static_cast<int64_t>(VDB_ROOT_DIM);

            auto it = roots.find(rootKey);
            if (fullRoot) {
                if (!active && VdbValueTraits<T>::EqualForPrune(value, background)) {
                    if (it != roots.end()) {
                        roots.erase(it);
                    }
                    return;
                }
                if (it == roots.end()) {
                    RootEntry entry;
                    entry.isChild    = false;
                    entry.tileActive = active;
                    entry.tileValue  = value;
                    roots.emplace(rootKey, std::move(entry));
                } else {
                    it->second.child.reset();
                    it->second.isChild    = false;
                    it->second.tileActive = active;
                    it->second.tileValue  = value;
                }
                return;
            }

            if (it == roots.end()) {
                if (!active && VdbValueTraits<T>::EqualForPrune(value, background)) {
                    return;
                }
                RootEntry entry;
                entry.isChild = true;
                entry.child   = CreateUniformInternal(background, false);
                it            = roots.emplace(rootKey, std::move(entry)).first;
            } else if (!it->second.isChild) {
                if (it->second.tileActive == active && VdbValueTraits<T>::EqualForPrune(it->second.tileValue, value)) {
                    return;
                }
                auto internal        = CreateUniformInternal(it->second.tileValue, it->second.tileActive);
                it->second.isChild   = true;
                it->second.tileActive = false;
                it->second.tileValue = T{};
                it->second.child     = std::move(internal);
            }

            InternalNode &internal = *it->second.child;
            const int64_t ox0      = std::max(box.minX, rx0) - rx0;
            const int64_t oy0      = std::max(box.minY, ry0) - ry0;
            const int64_t oz0      = std::max(box.minZ, rz0) - rz0;
            const int64_t ox1      = std::min(box.maxX, rx0 + static_cast<int64_t>(VDB_ROOT_DIM)) - rx0;
            const int64_t oy1      = std::min(box.maxY, ry0 + static_cast<int64_t>(VDB_ROOT_DIM)) - ry0;
            const int64_t oz1      = std::min(box.maxZ, rz0 + static_cast<int64_t>(VDB_ROOT_DIM)) - rz0;

            const uint32_t ix0 = static_cast<uint32_t>(ox0) >> VDB_LEAF_LOG2;
            const uint32_t iy0 = static_cast<uint32_t>(oy0) >> VDB_LEAF_LOG2;
            const uint32_t iz0 = static_cast<uint32_t>(oz0) >> VDB_LEAF_LOG2;
            const uint32_t ix1 = static_cast<uint32_t>(ox1 - 1) >> VDB_LEAF_LOG2;
            const uint32_t iy1 = static_cast<uint32_t>(oy1 - 1) >> VDB_LEAF_LOG2;
            const uint32_t iz1 = static_cast<uint32_t>(oz1 - 1) >> VDB_LEAF_LOG2;

            for (uint32_t iz = iz0; iz <= iz1; ++iz) {
                const int64_t sz0 = static_cast<int64_t>(iz * VDB_LEAF_DIM);
                const int64_t sz1 = sz0 + static_cast<int64_t>(VDB_LEAF_DIM);
                const uint32_t lz0 = static_cast<uint32_t>(std::max(oz0, sz0) - sz0);
                const uint32_t lz1 = static_cast<uint32_t>(std::min(oz1, sz1) - sz0);
                for (uint32_t iy = iy0; iy <= iy1; ++iy) {
                    const int64_t sy0 = static_cast<int64_t>(iy * VDB_LEAF_DIM);
                    const int64_t sy1 = sy0 + static_cast<int64_t>(VDB_LEAF_DIM);
                    const uint32_t ly0 = static_cast<uint32_t>(std::max(oy0, sy0) - sy0);
                    const uint32_t ly1 = static_cast<uint32_t>(std::min(oy1, sy1) - sy0);
                    for (uint32_t ix = ix0; ix <= ix1; ++ix) {
                        const int64_t sx0 = static_cast<int64_t>(ix * VDB_LEAF_DIM);
                        const int64_t sx1 = sx0 + static_cast<int64_t>(VDB_LEAF_DIM);
                        const uint32_t lx0 = static_cast<uint32_t>(std::max(ox0, sx0) - sx0);
                        const uint32_t lx1 = static_cast<uint32_t>(std::min(ox1, sx1) - sx0);

                        const uint32_t slot = VdbLocalLinearIndex(ix, iy, iz);
                        const bool fullSlot = (lx0 == 0u && lx1 == VDB_LEAF_DIM &&
                                               ly0 == 0u && ly1 == VDB_LEAF_DIM &&
                                               lz0 == 0u && lz1 == VDB_LEAF_DIM);
                        if (fullSlot) {
                            internal.children[slot].reset();
                            internal.childMask.reset(slot);
                            internal.tileActiveMask.set(slot, active);
                            internal.tileValues[slot] = value;
                            continue;
                        }

                        if (!internal.childMask.test(slot)) {
                            const bool slotActive = internal.tileActiveMask.test(slot);
                            const T   &slotValue  = internal.tileValues[slot];
                            if (slotActive == active && VdbValueTraits<T>::EqualForPrune(slotValue, value)) {
                                continue;
                            }
                            auto leaf = CreateUniformLeaf(slotValue, slotActive);
                            AttachLeaf(internal, slot, std::move(leaf));
                        }

                        LeafNode &leaf = *internal.children[slot];
                        for (uint32_t vz = lz0; vz < lz1; ++vz) {
                            for (uint32_t vy = ly0; vy < ly1; ++vy) {
                                for (uint32_t vx = lx0; vx < lx1; ++vx) {
                                    const uint32_t vIdx = VdbLocalLinearIndex(vx, vy, vz);
                                    leaf.values[vIdx]   = value;
                                    leaf.activeMask.set(vIdx, active);
                                }
                            }
                        }
                    }
                }
            }
        }

        VdbStatus FillBackgroundClear(const VdbIndexBox &box, const VdbEditBudget &budget)
        {
            std::vector<VdbCoord> intersecting;
            intersecting.reserve(roots.size());
            GrowthCount growth;
            for (const auto &[key, entry] : roots) {
                if (!BoxIntersectsRoot(box, key)) {
                    continue;
                }
                intersecting.push_back(key);
                TallyRootGrowth(box, key, &entry, background, false, growth);
                if (ExceedsBudget(growth, budget)) {
                    return VdbStatus::LimitExceeded;
                }
            }

            for (const VdbCoord &key : intersecting) {
                ApplyRootFill(box, key, background, false);
            }
            ++revision;
            return VdbStatus::Ok;
        }

        VdbStatus FillGeneral(const VdbIndexBox &box, const T &value, bool active, const VdbEditBudget &budget)
        {
            const int64_t rMinX = VdbFloorDivPow2(box.minX, VDB_ROOT_LOG2);
            const int64_t rMinY = VdbFloorDivPow2(box.minY, VDB_ROOT_LOG2);
            const int64_t rMinZ = VdbFloorDivPow2(box.minZ, VDB_ROOT_LOG2);
            const int64_t rMaxX = VdbFloorDivPow2(box.maxX - 1, VDB_ROOT_LOG2);
            const int64_t rMaxY = VdbFloorDivPow2(box.maxY - 1, VDB_ROOT_LOG2);
            const int64_t rMaxZ = VdbFloorDivPow2(box.maxZ - 1, VDB_ROOT_LOG2);

            const uint64_t rxCount = static_cast<uint64_t>(rMaxX - rMinX) + 1u;
            const uint64_t ryCount = static_cast<uint64_t>(rMaxY - rMinY) + 1u;
            const uint64_t rzCount = static_cast<uint64_t>(rMaxZ - rMinZ) + 1u;

            uint64_t rxy          = 0u;
            uint64_t touchedRoots = 0u;
            if (!TryCheckedMulU64(rxCount, ryCount, rxy) || !TryCheckedMulU64(rxy, rzCount, touchedRoots)) {
                return VdbStatus::LimitExceeded;
            }

            const uint64_t rootBudgetCap = std::min(budget.maxNewRootEntries, budget.maxTotalNewNodes);
            const uint64_t existingCount = static_cast<uint64_t>(roots.size());
            if (touchedRoots > existingCount && (touchedRoots - existingCount) > rootBudgetCap) {
                return VdbStatus::LimitExceeded;
            }

            GrowthCount growth;
            for (int64_t rz = rMinZ; rz <= rMaxZ; ++rz) {
                for (int64_t ry = rMinY; ry <= rMaxY; ++ry) {
                    for (int64_t rx = rMinX; rx <= rMaxX; ++rx) {
                        const VdbCoord key{static_cast<int32_t>(rx), static_cast<int32_t>(ry), static_cast<int32_t>(rz)};
                        const auto     it = roots.find(key);
                        TallyRootGrowth(box, key, it != roots.end() ? &it->second : nullptr, value, active, growth);
                        if (ExceedsBudget(growth, budget)) {
                            return VdbStatus::LimitExceeded;
                        }
                    }
                }
            }

            for (int64_t rz = rMinZ; rz <= rMaxZ; ++rz) {
                for (int64_t ry = rMinY; ry <= rMaxY; ++ry) {
                    for (int64_t rx = rMinX; rx <= rMaxX; ++rx) {
                        const VdbCoord key{static_cast<int32_t>(rx), static_cast<int32_t>(ry), static_cast<int32_t>(rz)};
                        ApplyRootFill(box, key, value, active);
                    }
                }
            }

            ++revision;
            return VdbStatus::Ok;
        }

        template <typename Visitor>
        static bool InvokeVisitor(Visitor &&visitor, const VdbRegion<T> &region)
        {
            if constexpr (std::is_same_v<std::invoke_result_t<Visitor &, const VdbRegion<T> &>, bool>) {
                return visitor(region);
            } else {
                visitor(region);
                return true;
            }
        }

        template <typename Visitor>
        void VisitRegionsImpl(Visitor &&visitor, bool activeOnly) const
        {
            std::vector<std::pair<VdbCoord, const RootEntry *>> sortedRoots;
            sortedRoots.reserve(roots.size());
            for (const auto &[key, entry] : roots) {
                sortedRoots.emplace_back(key, &entry);
            }
            std::sort(sortedRoots.begin(), sortedRoots.end(), [](const auto &lhs, const auto &rhs) {
                return lhs.first < rhs.first;
            });

            for (const auto &[key, entryPtr] : sortedRoots) {
                const RootEntry &entry = *entryPtr;
                const int64_t    rx0   = static_cast<int64_t>(key.x) * static_cast<int64_t>(VDB_ROOT_DIM);
                const int64_t    ry0   = static_cast<int64_t>(key.y) * static_cast<int64_t>(VDB_ROOT_DIM);
                const int64_t    rz0   = static_cast<int64_t>(key.z) * static_cast<int64_t>(VDB_ROOT_DIM);

                if (!entry.isChild) {
                    const bool include = activeOnly
                                             ? entry.tileActive
                                             : (entry.tileActive || !VdbValueTraits<T>::EqualForPrune(entry.tileValue, background));
                    if (include) {
                        const VdbRegion<T> region{
                            VdbIndexBox{rx0, ry0, rz0, rx0 + VDB_ROOT_DIM, ry0 + VDB_ROOT_DIM, rz0 + VDB_ROOT_DIM},
                            entry.tileValue,
                            entry.tileActive,
                            true,
                        };
                        if (!InvokeVisitor(visitor, region)) {
                            return;
                        }
                    }
                    continue;
                }

                const InternalNode &internal = *entry.child;
                for (uint32_t iz = 0u; iz < VDB_INTERNAL_DIM; ++iz) {
                    for (uint32_t iy = 0u; iy < VDB_INTERNAL_DIM; ++iy) {
                        for (uint32_t ix = 0u; ix < VDB_INTERNAL_DIM; ++ix) {
                            const uint32_t slot = VdbLocalLinearIndex(ix, iy, iz);
                            const int64_t  lx0  = rx0 + static_cast<int64_t>(ix * VDB_LEAF_DIM);
                            const int64_t  ly0  = ry0 + static_cast<int64_t>(iy * VDB_LEAF_DIM);
                            const int64_t  lz0  = rz0 + static_cast<int64_t>(iz * VDB_LEAF_DIM);

                            if (!internal.childMask.test(slot)) {
                                const bool slotActive = internal.tileActiveMask.test(slot);
                                const T   &slotValue  = internal.tileValues[slot];
                                const bool include =
                                    activeOnly ? slotActive : (slotActive || !VdbValueTraits<T>::EqualForPrune(slotValue, background));
                                if (include) {
                                    const VdbRegion<T> region{
                                        VdbIndexBox{lx0, ly0, lz0, lx0 + VDB_LEAF_DIM, ly0 + VDB_LEAF_DIM, lz0 + VDB_LEAF_DIM},
                                        slotValue,
                                        slotActive,
                                        true,
                                    };
                                    if (!InvokeVisitor(visitor, region)) {
                                        return;
                                    }
                                }
                                continue;
                            }

                            const LeafNode &leaf = *internal.children[slot];
                            if (activeOnly && leaf.activeMask.none()) {
                                continue;
                            }
                            for (uint32_t vz = 0u; vz < VDB_LEAF_DIM; ++vz) {
                                for (uint32_t vy = 0u; vy < VDB_LEAF_DIM; ++vy) {
                                    for (uint32_t vx = 0u; vx < VDB_LEAF_DIM; ++vx) {
                                        const uint32_t vIdx    = VdbLocalLinearIndex(vx, vy, vz);
                                        const bool     vActive = leaf.activeMask.test(vIdx);
                                        const T       &vVal    = leaf.values[vIdx];
                                        const bool     include =
                                            activeOnly ? vActive : (vActive || !VdbValueTraits<T>::EqualForPrune(vVal, background));
                                        if (include) {
                                            const int64_t      px = lx0 + static_cast<int64_t>(vx);
                                            const int64_t      py = ly0 + static_cast<int64_t>(vy);
                                            const int64_t      pz = lz0 + static_cast<int64_t>(vz);
                                            const VdbRegion<T> region{
                                                VdbIndexBox{px, py, pz, px + 1, py + 1, pz + 1},
                                                vVal,
                                                vActive,
                                                false,
                                            };
                                            if (!InvokeVisitor(visitor, region)) {
                                                return;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        T                                                    background{};
        uint64_t                                             revision = 0u;
        VdbEditBudget                                        editBudget;
        std::unordered_map<VdbCoord, RootEntry, VdbCoordHash> roots;
    };

} // namespace sky
