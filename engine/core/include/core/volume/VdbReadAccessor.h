//
// Created on 2026/12/20.
//

#pragma once

#include <core/volume/VdbTree.h>

namespace sky {

    // Non-owning per-thread read cache; tree must outlive accessor and must not be mutated concurrently.
    template <typename T>
    class VdbReadAccessor {
    public:
        explicit VdbReadAccessor(const VdbTree<T> &inTree) noexcept
            : tree(&inTree)
            , cachedRevision(inTree.GetRevision())
        {
        }

        VdbReadAccessor(const VdbReadAccessor &)            = delete;
        VdbReadAccessor &operator=(const VdbReadAccessor &) = delete;
        VdbReadAccessor(VdbReadAccessor &&)                 = default;
        VdbReadAccessor &operator=(VdbReadAccessor &&)      = default;

        void Invalidate() noexcept
        {
            hasInternal    = false;
            hasLeaf        = false;
            cachedInternal = nullptr;
            cachedLeaf     = nullptr;
        }

        uint64_t GetCachedRevision() const noexcept
        {
            return cachedRevision;
        }

        VdbSample<T> Read(const VdbCoord &coord) noexcept
        {
            const uint64_t currentRevision = tree->GetRevision();
            if (currentRevision != cachedRevision) {
                Invalidate();
                cachedRevision = currentRevision;
            }

            const VdbAddress addr = VdbDecomposeCoord(coord);
            if (hasLeaf && cachedLeafRoot == addr.rootBlock && cachedLeafSlot == addr.internalSlot) {
                return VdbSample<T>{cachedLeaf->values[addr.leafVoxel], cachedLeaf->activeMask.test(addr.leafVoxel)};
            }

            if (hasInternal && cachedInternalRoot == addr.rootBlock) {
                return ReadFromInternal(*cachedInternal, addr);
            }

            const auto it = tree->roots.find(addr.rootBlock);
            if (it == tree->roots.end()) {
                return VdbSample<T>{tree->background, false};
            }
            const auto &entry = it->second;
            if (!entry.isChild) {
                return VdbSample<T>{entry.tileValue, entry.tileActive};
            }

            cachedInternalRoot = addr.rootBlock;
            cachedInternal     = entry.child.get();
            hasInternal        = true;
            return ReadFromInternal(*cachedInternal, addr);
        }

    private:
        using InternalNode = typename VdbTree<T>::InternalNode;
        using LeafNode     = typename VdbTree<T>::LeafNode;

        VdbSample<T> ReadFromInternal(const InternalNode &internal, const VdbAddress &addr) noexcept
        {
            if (!internal.childMask.test(addr.internalSlot)) {
                return VdbSample<T>{internal.tileValues[addr.internalSlot], internal.tileActiveMask.test(addr.internalSlot)};
            }
            cachedLeafRoot = addr.rootBlock;
            cachedLeafSlot = addr.internalSlot;
            cachedLeaf     = internal.children[addr.internalSlot].get();
            hasLeaf        = true;
            return VdbSample<T>{cachedLeaf->values[addr.leafVoxel], cachedLeaf->activeMask.test(addr.leafVoxel)};
        }

        const VdbTree<T>   *tree           = nullptr;
        uint64_t            cachedRevision = 0u;
        bool                hasInternal    = false;
        VdbCoord            cachedInternalRoot;
        const InternalNode *cachedInternal = nullptr;
        bool                hasLeaf        = false;
        VdbCoord            cachedLeafRoot;
        uint32_t            cachedLeafSlot = 0u;
        const LeafNode     *cachedLeaf     = nullptr;
    };

} // namespace sky
