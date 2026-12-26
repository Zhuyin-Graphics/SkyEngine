//
// Created on 2026/12/20.
//

#pragma once

#include <core/type/Rtti.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetProduct.h>
#include <framework/serialization/Any.h>
#include <framework/serialization/SerializationContext.h>

#include <cstdint>
#include <functional>
#include <string_view>
#include <vector>

namespace sky {

    inline constexpr uint32_t MAX_REFLECTION_VISIT_DEPTH = 32u;

    enum class ReflectedTypeKind : uint8_t {
        Unsupported = 0,
        AssetRef,
        Uuid,
        Scalar,
        String,
        Name,
        Math,
        Enum,
        Any,
        Sequence,
        FixedArray,
        Optional,
        Associative,
        Struct,
        END
    };

    ReflectedTypeKind ClassifyReflectedType(const TypeInfoRT *info);

    const TypeInfoRT *ResolveReflectedTypeInfo(const TypeInfoRT *direct, const Uuid &id);
    const TypeInfoRT *ResolveContainerValueTypeInfo(const ContainerInfo *container);
    const TypeInfoRT *ResolveContainerKeyTypeInfo(const ContainerInfo *container);
    bool              HasCompositeContainer(const ContainerInfo *container);

    Any  MakeDefaultReflectedAny(const TypeInfoRT *info);
    bool CanAssignReflectedValue(const TypeInfoRT *info);
    bool AssignReflectedValue(const TypeInfoRT *info, void *src, void *dst);

    struct ReflectionVisitContext {
        const TypeInfoRT                *ownerType = nullptr;
        const serialize::TypeMemberNode *member    = nullptr;
        std::string_view                 memberName;
        uint32_t                         depth  = 0u;
        bool                             isKey  = false;
        bool                             isSoft = false;
    };

    struct ConstReflectionVisitor {
        virtual ~ConstReflectionVisitor() = default;

        virtual bool OnAssetRef(const ReflectionVisitContext &ctx, std::string_view assetType, const Uuid &id)
        {
            (void)ctx;
            (void)assetType;
            (void)id;
            return true;
        }

        virtual bool OnEnum(const ReflectionVisitContext &ctx, const TypeInfoRT *info, const void *ptr)
        {
            (void)ctx;
            (void)info;
            (void)ptr;
            return true;
        }

        virtual bool OnLeaf(const ReflectionVisitContext &ctx, const TypeInfoRT *info, const void *ptr)
        {
            (void)ctx;
            (void)info;
            (void)ptr;
            return true;
        }

        virtual bool BeginStruct(const ReflectionVisitContext &ctx, const TypeNode &node)
        {
            (void)ctx;
            (void)node;
            return true;
        }

        virtual void EndStruct(const ReflectionVisitContext &ctx, const TypeNode &node)
        {
            (void)ctx;
            (void)node;
        }
    };

    struct MutableReflectionVisitor {
        virtual ~MutableReflectionVisitor() = default;

        virtual bool OnAssetRef(const ReflectionVisitContext &ctx, std::string_view assetType, Uuid &id, bool &outModified)
        {
            (void)ctx;
            (void)assetType;
            (void)id;
            outModified = false;
            return true;
        }

        virtual bool OnLeaf(const ReflectionVisitContext &ctx, const TypeInfoRT *info, void *ptr, bool &outModified)
        {
            (void)ctx;
            (void)info;
            (void)ptr;
            outModified = false;
            return true;
        }
    };

    bool VisitReflectedValue(const TypeInfoRT       *info,
                             const void             *ptr,
                             ConstReflectionVisitor &visitor,
                             uint32_t                maxDepth = MAX_REFLECTION_VISIT_DEPTH);

    bool VisitReflectedObject(const TypeNode         *node,
                              const void             *object,
                              ConstReflectionVisitor &visitor,
                              uint32_t                maxDepth = MAX_REFLECTION_VISIT_DEPTH);

    bool VisitReflectedValueMutable(const TypeInfoRT         *info,
                                    void                     *ptr,
                                    MutableReflectionVisitor &visitor,
                                    bool                     *outModified = nullptr,
                                    uint32_t                  maxDepth    = MAX_REFLECTION_VISIT_DEPTH);

    bool VisitReflectedObjectMutable(const TypeNode           *node,
                                     void                     *object,
                                     MutableReflectionVisitor &visitor,
                                     bool                     *outModified = nullptr,
                                     uint32_t                  maxDepth    = MAX_REFLECTION_VISIT_DEPTH);

    // Return true when id was remapped in place.
    using AssetRefRemapFn = std::function<bool(std::string_view assetType, Uuid &id)>;

    bool CollectReflectedAssetReferences(const TypeInfoRT                   *info,
                                         const void                         *ptr,
                                         std::vector<AssetProductReference> &out,
                                         uint32_t                            maxDepth = MAX_REFLECTION_VISIT_DEPTH);

    bool CollectReflectedAssetReferences(const TypeNode                     *node,
                                         const void                         *object,
                                         std::vector<AssetProductReference> &out,
                                         uint32_t                            maxDepth = MAX_REFLECTION_VISIT_DEPTH);

    bool RemapReflectedAssetReferences(const TypeInfoRT      *info,
                                       void                  *ptr,
                                       const AssetRefRemapFn &remapFn,
                                       bool                  *outModified = nullptr,
                                       uint32_t               maxDepth    = MAX_REFLECTION_VISIT_DEPTH);

    bool RemapReflectedAssetReferences(const TypeNode        *node,
                                       void                  *object,
                                       const AssetRefRemapFn &remapFn,
                                       bool                  *outModified = nullptr,
                                       uint32_t               maxDepth    = MAX_REFLECTION_VISIT_DEPTH);

} // namespace sky
