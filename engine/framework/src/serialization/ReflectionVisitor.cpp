//
// Created on 2026/12/20.
//

#include <framework/serialization/ReflectionVisitor.h>

#include <core/math/Color.h>
#include <core/math/Matrix4.h>
#include <core/math/Quaternion.h>
#include <core/math/Vector2.h>
#include <core/math/Vector3.h>
#include <core/math/Vector4.h>
#include <core/name/Name.h>
#include <framework/asset/AssetRef.h>
#include <framework/serialization/ArrayVisitor.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <string>

namespace sky {

    namespace {
        bool IsMathType(const TypeInfoRT *info)
        {
            if (info == nullptr || !static_cast<bool>(info->registeredId)) {
                return false;
            }
            const Uuid &id = info->registeredId;
            return id == TypeInfo<Vector2>::RegisteredId() || id == TypeInfo<Vector3>::RegisteredId() ||
                   id == TypeInfo<Vector4>::RegisteredId() || id == TypeInfo<Quaternion>::RegisteredId() ||
                   id == TypeInfo<Color>::RegisteredId() || id == TypeInfo<Matrix4>::RegisteredId();
        }

        void AppendUniqueAssetReference(const Uuid &id, std::string_view type, bool isSoft, std::vector<AssetProductReference> &out)
        {
            if (!id || type.empty()) {
                return;
            }
            for (auto &existing : out) {
                if (existing.uuid == id && existing.type == type) {
                    existing.isSoft = existing.isSoft && isSoft;
                    return;
                }
            }
            out.push_back({id, std::string(type), isSoft});
        }

        bool VisitConstInternal(const TypeInfoRT               *info,
                                const void                     *ptr,
                                ConstReflectionVisitor         &visitor,
                                const ReflectionVisitContext   &ctx,
                                uint32_t                        maxDepth);

        bool VisitObjectConstInternal(const TypeNode               *node,
                                      const void                   *object,
                                      ConstReflectionVisitor       &visitor,
                                      const ReflectionVisitContext &ctx,
                                      uint32_t                      maxDepth)
        {
            if (node == nullptr || object == nullptr) {
                return true;
            }
            if (ctx.depth > maxDepth) {
                return false;
            }
            if (!visitor.BeginStruct(ctx, *node)) {
                return false;
            }
            const auto *seqVisitorInfo = TypeInfo<SequenceVisitor>::RtInfo();
            for (const auto &[memberName, member] : node->members) {
                if (member.isStatic || member.info == nullptr || detail::SameTypeInfo(member.info, seqVisitorInfo)) {
                    continue;
                }
                const void *memberPtr = nullptr;
                Any         owned;
                if (member.addressFn != nullptr) {
                    memberPtr = member.addressFn(const_cast<void *>(object));
                } else if (member.getterConstFn != nullptr) {
                    owned     = member.getterConstFn(object);
                    memberPtr = owned.Data();
                } else if (member.getterFn != nullptr) {
                    owned     = member.getterFn(const_cast<void *>(object));
                    memberPtr = owned.Data();
                }
                if (memberPtr == nullptr) {
                    continue;
                }
                ReflectionVisitContext childCtx;
                childCtx.ownerType  = node->info;
                childCtx.member     = &member;
                childCtx.memberName = memberName;
                childCtx.depth      = ctx.depth + 1u;
                childCtx.isKey      = ctx.isKey;
                if (!VisitConstInternal(member.info, memberPtr, visitor, childCtx, maxDepth)) {
                    visitor.EndStruct(ctx, *node);
                    return false;
                }
            }
            visitor.EndStruct(ctx, *node);
            return true;
        }

        bool VisitConstInternal(const TypeInfoRT             *info,
                                const void                   *ptr,
                                ConstReflectionVisitor       &visitor,
                                const ReflectionVisitContext &ctx,
                                uint32_t                      maxDepth)
        {
            if (info == nullptr || ptr == nullptr) {
                return true;
            }
            if (ctx.depth > maxDepth) {
                return false;
            }

            switch (ClassifyReflectedType(info)) {
            case ReflectedTypeKind::AssetRef:
                if (const auto *refInfo = GetAssetRefInfo(info); refInfo != nullptr && refInfo->readUuid != nullptr) {
                    ReflectionVisitContext refCtx = ctx;
                    refCtx.isSoft                 = refInfo->isSoft;
                    return visitor.OnAssetRef(refCtx, refInfo->assetType, refInfo->readUuid(ptr));
                }
                return true;
            case ReflectedTypeKind::Enum:
                return visitor.OnEnum(ctx, info, ptr);
            case ReflectedTypeKind::Uuid:
            case ReflectedTypeKind::Scalar:
            case ReflectedTypeKind::String:
            case ReflectedTypeKind::Name:
            case ReflectedTypeKind::Math:
                return visitor.OnLeaf(ctx, info, ptr);
            case ReflectedTypeKind::Any: {
                const auto &any = *static_cast<const Any *>(ptr);
                if (!visitor.OnLeaf(ctx, info, ptr)) {
                    return false;
                }
                if (any && any.Info() != nullptr && any.Data() != nullptr) {
                    ReflectionVisitContext childCtx = ctx;
                    childCtx.depth                  = ctx.depth + 1u;
                    return VisitConstInternal(any.Info(), any.Data(), visitor, childCtx, maxDepth);
                }
                return true;
            }
            case ReflectedTypeKind::Sequence: {
                const auto *elemInfo = ResolveContainerValueTypeInfo(info->containerInfo);
                if (elemInfo == nullptr) {
                    return true;
                }
                struct SeqCtx {
                    const TypeInfoRT             *elemInfo;
                    ConstReflectionVisitor       *visitor;
                    const ReflectionVisitContext *parentCtx;
                    uint32_t                      maxDepth;
                    bool                          ok = true;
                };
                SeqCtx seqCtx{elemInfo, &visitor, &ctx, maxDepth, true};
                info->containerInfo->sequenceView->ForEachConst(
                    ptr,
                    [](const void *elem, void *user) {
                        auto *c = static_cast<SeqCtx *>(user);
                        if (!c->ok) {
                            return;
                        }
                        ReflectionVisitContext childCtx = *c->parentCtx;
                        childCtx.depth                  = c->parentCtx->depth + 1u;
                        c->ok                           = VisitConstInternal(c->elemInfo, elem, *c->visitor, childCtx, c->maxDepth);
                    },
                    &seqCtx);
                return seqCtx.ok;
            }
            case ReflectedTypeKind::FixedArray: {
                const auto *elemInfo = ResolveContainerValueTypeInfo(info->containerInfo);
                if (elemInfo == nullptr) {
                    return true;
                }
                struct ArrCtx {
                    const TypeInfoRT             *elemInfo;
                    ConstReflectionVisitor       *visitor;
                    const ReflectionVisitContext *parentCtx;
                    uint32_t                      maxDepth;
                    bool                          ok = true;
                };
                ArrCtx arrCtx{elemInfo, &visitor, &ctx, maxDepth, true};
                info->containerInfo->fixedArrayView->ForEachConst(
                    ptr,
                    [](const void *elem, void *user) {
                        auto *c = static_cast<ArrCtx *>(user);
                        if (!c->ok) {
                            return;
                        }
                        ReflectionVisitContext childCtx = *c->parentCtx;
                        childCtx.depth                  = c->parentCtx->depth + 1u;
                        c->ok                           = VisitConstInternal(c->elemInfo, elem, *c->visitor, childCtx, c->maxDepth);
                    },
                    &arrCtx);
                return arrCtx.ok;
            }
            case ReflectedTypeKind::Optional: {
                if (!info->containerInfo->optionalView->HasValue(ptr)) {
                    return true;
                }
                const auto *elemInfo = ResolveContainerValueTypeInfo(info->containerInfo);
                if (elemInfo == nullptr) {
                    return true;
                }
                ReflectionVisitContext childCtx = ctx;
                childCtx.depth                  = ctx.depth + 1u;
                return VisitConstInternal(elemInfo, info->containerInfo->optionalView->GetConstValue(ptr), visitor, childCtx, maxDepth);
            }
            case ReflectedTypeKind::Associative: {
                auto       *view    = info->containerInfo->associativeView;
                const auto *keyInfo = ResolveContainerKeyTypeInfo(info->containerInfo);
                const auto *valInfo = view->IsMap() ? ResolveContainerValueTypeInfo(info->containerInfo) : nullptr;
                struct AssocCtx {
                    const TypeInfoRT             *keyInfo;
                    const TypeInfoRT             *valInfo;
                    bool                          isMap;
                    ConstReflectionVisitor       *visitor;
                    const ReflectionVisitContext *parentCtx;
                    uint32_t                      maxDepth;
                    bool                          ok = true;
                };
                AssocCtx assocCtx{keyInfo, valInfo, view->IsMap(), &visitor, &ctx, maxDepth, true};
                view->ForEachConst(
                    ptr,
                    [](const void *key, const void *val, void *user) {
                        auto *c = static_cast<AssocCtx *>(user);
                        if (!c->ok) {
                            return;
                        }
                        if (c->keyInfo != nullptr && key != nullptr) {
                            ReflectionVisitContext keyCtx = *c->parentCtx;
                            keyCtx.depth                  = c->parentCtx->depth + 1u;
                            keyCtx.isKey                  = true;
                            if (!VisitConstInternal(c->keyInfo, key, *c->visitor, keyCtx, c->maxDepth)) {
                                c->ok = false;
                                return;
                            }
                        }
                        if (c->isMap && c->valInfo != nullptr && val != nullptr) {
                            ReflectionVisitContext valCtx = *c->parentCtx;
                            valCtx.depth                  = c->parentCtx->depth + 1u;
                            valCtx.isKey                  = false;
                            if (!VisitConstInternal(c->valInfo, val, *c->visitor, valCtx, c->maxDepth)) {
                                c->ok = false;
                            }
                        }
                    },
                    &assocCtx);
                return assocCtx.ok;
            }
            case ReflectedTypeKind::Struct: {
                const TypeNode *node = GetTypeNode(info);
                if (node == nullptr) {
                    return true;
                }
                return VisitObjectConstInternal(node, ptr, visitor, ctx, maxDepth);
            }
            case ReflectedTypeKind::Unsupported:
            case ReflectedTypeKind::END:
            default:
                return visitor.OnLeaf(ctx, info, ptr);
            }
        }

        bool VisitMutableInternal(const TypeInfoRT             *info,
                                  void                         *ptr,
                                  MutableReflectionVisitor     &visitor,
                                  const ReflectionVisitContext &ctx,
                                  bool                         &anyModified,
                                  uint32_t                      maxDepth);

        bool VisitObjectMutableInternal(const TypeNode               *node,
                                        void                         *object,
                                        MutableReflectionVisitor     &visitor,
                                        const ReflectionVisitContext &ctx,
                                        bool                         &anyModified,
                                        uint32_t                      maxDepth)
        {
            if (node == nullptr || object == nullptr) {
                return true;
            }
            if (ctx.depth > maxDepth) {
                return false;
            }
            const auto *seqVisitorInfo = TypeInfo<SequenceVisitor>::RtInfo();
            for (const auto &[memberName, member] : node->members) {
                if (member.isStatic || member.info == nullptr || detail::SameTypeInfo(member.info, seqVisitorInfo)) {
                    continue;
                }
                ReflectionVisitContext childCtx;
                childCtx.ownerType  = node->info;
                childCtx.member     = &member;
                childCtx.memberName = memberName;
                childCtx.depth      = ctx.depth + 1u;
                childCtx.isKey      = false;

                bool memberModified = false;
                if (member.addressFn != nullptr) {
                    void *memberPtr = member.addressFn(object);
                    if (memberPtr == nullptr) {
                        continue;
                    }
                    if (!VisitMutableInternal(member.info, memberPtr, visitor, childCtx, memberModified, maxDepth)) {
                        return false;
                    }
                    if (memberModified) {
                        anyModified = true;
                        if (member.valueChangedFn != nullptr) {
                            member.valueChangedFn(object);
                        }
                    }
                } else if ((member.getterFn != nullptr || member.getterConstFn != nullptr) && member.setterFn != nullptr) {
                    Any copy = member.getterFn != nullptr ? member.getterFn(object) : member.getterConstFn(object);
                    if (!copy) {
                        continue;
                    }
                    if (!VisitMutableInternal(member.info, copy.Data(), visitor, childCtx, memberModified, maxDepth)) {
                        return false;
                    }
                    if (memberModified) {
                        if (!member.setterFn(object, copy.Data())) {
                            return false;
                        }
                        anyModified = true;
                        if (member.valueChangedFn != nullptr) {
                            member.valueChangedFn(object);
                        }
                    }
                }
            }
            return true;
        }

        bool VisitMutableInternal(const TypeInfoRT             *info,
                                  void                         *ptr,
                                  MutableReflectionVisitor     &visitor,
                                  const ReflectionVisitContext &ctx,
                                  bool                         &anyModified,
                                  uint32_t                      maxDepth)
        {
            if (info == nullptr || ptr == nullptr) {
                return true;
            }
            if (ctx.depth > maxDepth) {
                return false;
            }

            switch (ClassifyReflectedType(info)) {
            case ReflectedTypeKind::AssetRef:
                if (const auto *refInfo = GetAssetRefInfo(info);
                    refInfo != nullptr && refInfo->readUuid != nullptr && refInfo->writeUuid != nullptr) {
                    ReflectionVisitContext refCtx = ctx;
                    refCtx.isSoft                 = refInfo->isSoft;
                    Uuid id                       = refInfo->readUuid(ptr);
                    bool modified                 = false;
                    if (!visitor.OnAssetRef(refCtx, refInfo->assetType, id, modified)) {
                        return false;
                    }
                    if (modified) {
                        refInfo->writeUuid(ptr, id);
                        anyModified = true;
                    }
                }
                return true;
            case ReflectedTypeKind::Any: {
                bool modified = false;
                if (!visitor.OnLeaf(ctx, info, ptr, modified)) {
                    return false;
                }
                if (modified) {
                    anyModified = true;
                }
                auto &any = *static_cast<Any *>(ptr);
                if (any && any.Info() != nullptr && any.Data() != nullptr) {
                    ReflectionVisitContext childCtx = ctx;
                    childCtx.depth                  = ctx.depth + 1u;
                    return VisitMutableInternal(any.Info(), any.Data(), visitor, childCtx, anyModified, maxDepth);
                }
                return true;
            }
            case ReflectedTypeKind::Sequence: {
                const auto *elemInfo = ResolveContainerValueTypeInfo(info->containerInfo);
                if (elemInfo == nullptr) {
                    return true;
                }
                auto        *seq   = info->containerInfo->sequenceView;
                const size_t count = seq->Count(ptr);
                for (size_t i = 0; i < count; ++i) {
                    ReflectionVisitContext childCtx = ctx;
                    childCtx.depth                  = ctx.depth + 1u;
                    if (!VisitMutableInternal(elemInfo, seq->GetByIndex(ptr, i), visitor, childCtx, anyModified, maxDepth)) {
                        return false;
                    }
                }
                return true;
            }
            case ReflectedTypeKind::FixedArray: {
                const auto *elemInfo = ResolveContainerValueTypeInfo(info->containerInfo);
                if (elemInfo == nullptr) {
                    return true;
                }
                auto        *arr   = info->containerInfo->fixedArrayView;
                const size_t count = arr->Count();
                for (size_t i = 0; i < count; ++i) {
                    ReflectionVisitContext childCtx = ctx;
                    childCtx.depth                  = ctx.depth + 1u;
                    if (!VisitMutableInternal(elemInfo, arr->GetByIndex(ptr, i), visitor, childCtx, anyModified, maxDepth)) {
                        return false;
                    }
                }
                return true;
            }
            case ReflectedTypeKind::Optional: {
                auto *opt = info->containerInfo->optionalView;
                if (!opt->HasValue(ptr)) {
                    return true;
                }
                const auto *elemInfo = ResolveContainerValueTypeInfo(info->containerInfo);
                if (elemInfo == nullptr) {
                    return true;
                }
                ReflectionVisitContext childCtx = ctx;
                childCtx.depth                  = ctx.depth + 1u;
                return VisitMutableInternal(elemInfo, opt->GetValue(ptr), visitor, childCtx, anyModified, maxDepth);
            }
            case ReflectedTypeKind::Associative: {
                auto *view = info->containerInfo->associativeView;
                // Map/set keys stay immutable to preserve associative container ordering and hash invariants.
                if (!view->IsMap()) {
                    return true;
                }
                const auto *valInfo = ResolveContainerValueTypeInfo(info->containerInfo);
                if (valInfo == nullptr) {
                    return true;
                }
                struct MapMutCtx {
                    const TypeInfoRT             *valInfo;
                    MutableReflectionVisitor     *visitor;
                    const ReflectionVisitContext *parentCtx;
                    bool                         *anyModified;
                    uint32_t                      maxDepth;
                    bool                          ok = true;
                };
                MapMutCtx mapCtx{valInfo, &visitor, &ctx, &anyModified, maxDepth, true};
                view->ForEachMutableValue(
                    ptr,
                    [](const void *, void *val, void *user) {
                        auto *c = static_cast<MapMutCtx *>(user);
                        if (!c->ok || val == nullptr) {
                            return;
                        }
                        ReflectionVisitContext valCtx = *c->parentCtx;
                        valCtx.depth                  = c->parentCtx->depth + 1u;
                        valCtx.isKey                  = false;
                        c->ok                         = VisitMutableInternal(c->valInfo, val, *c->visitor, valCtx, *c->anyModified, c->maxDepth);
                    },
                    &mapCtx);
                return mapCtx.ok;
            }
            case ReflectedTypeKind::Struct: {
                const TypeNode *node = GetTypeNode(info);
                if (node == nullptr) {
                    return true;
                }
                return VisitObjectMutableInternal(node, ptr, visitor, ctx, anyModified, maxDepth);
            }
            case ReflectedTypeKind::Enum:
            case ReflectedTypeKind::Uuid:
            case ReflectedTypeKind::Scalar:
            case ReflectedTypeKind::String:
            case ReflectedTypeKind::Name:
            case ReflectedTypeKind::Math:
            case ReflectedTypeKind::Unsupported:
            case ReflectedTypeKind::END:
            default: {
                bool modified = false;
                if (!visitor.OnLeaf(ctx, info, ptr, modified)) {
                    return false;
                }
                if (modified) {
                    anyModified = true;
                }
                return true;
            }
            }
        }

        struct AssetReferenceCollectorVisitor final : ConstReflectionVisitor {
            std::vector<AssetProductReference> &out;

            explicit AssetReferenceCollectorVisitor(std::vector<AssetProductReference> &target) : out(target)
            {
            }

            bool OnAssetRef(const ReflectionVisitContext &ctx, std::string_view assetType, const Uuid &id) override
            {
                AppendUniqueAssetReference(id, assetType, ctx.isSoft, out);
                return true;
            }
        };

        struct AssetReferenceRemapperVisitor final : MutableReflectionVisitor {
            const AssetRefRemapFn &remapFn;

            explicit AssetReferenceRemapperVisitor(const AssetRefRemapFn &fn) : remapFn(fn)
            {
            }

            bool OnAssetRef(const ReflectionVisitContext &, std::string_view assetType, Uuid &id, bool &outModified) override
            {
                outModified = remapFn ? remapFn(assetType, id) : false;
                return true;
            }
        };
    } // namespace

    ReflectedTypeKind ClassifyReflectedType(const TypeInfoRT *info)
    {
        if (info == nullptr || info->staticInfo == nullptr || info->staticInfo->isPointer) {
            return ReflectedTypeKind::Unsupported;
        }
        if (GetAssetRefInfo(info) != nullptr) {
            return ReflectedTypeKind::AssetRef;
        }
        if (info->containerInfo != nullptr) {
            if (info->containerInfo->sequenceView != nullptr) {
                return ReflectedTypeKind::Sequence;
            }
            if (info->containerInfo->fixedArrayView != nullptr) {
                return ReflectedTypeKind::FixedArray;
            }
            if (info->containerInfo->optionalView != nullptr) {
                return ReflectedTypeKind::Optional;
            }
            if (info->containerInfo->associativeView != nullptr) {
                return ReflectedTypeKind::Associative;
            }
        }
        if (info->staticInfo->isEnum) {
            return ReflectedTypeKind::Enum;
        }
        if (info->staticInfo->primitiveKind != PrimitiveKind::NONE && info->staticInfo->primitiveKind != PrimitiveKind::END) {
            return ReflectedTypeKind::Scalar;
        }
        if (detail::SameTypeInfo(info, TypeInfo<std::string>::RtInfo())) {
            return ReflectedTypeKind::String;
        }
        if (detail::SameTypeInfo(info, TypeInfo<Uuid>::RtInfo())) {
            return ReflectedTypeKind::Uuid;
        }
        if (detail::SameTypeInfo(info, TypeInfo<Name>::RtInfo())) {
            return ReflectedTypeKind::Name;
        }
        if (detail::SameTypeInfo(info, TypeInfo<Any>::RtInfo())) {
            return ReflectedTypeKind::Any;
        }
        if (IsMathType(info)) {
            return ReflectedTypeKind::Math;
        }
        const TypeNode *node = GetTypeNode(info);
        if (node != nullptr && !node->members.empty()) {
            return ReflectedTypeKind::Struct;
        }
        return ReflectedTypeKind::Unsupported;
    }

    const TypeInfoRT *ResolveReflectedTypeInfo(const TypeInfoRT *direct, const Uuid &id)
    {
        if (direct != nullptr) {
            return direct;
        }
        const TypeNode *node = static_cast<bool>(id) ? GetTypeNode(id) : nullptr;
        return node != nullptr ? node->info : nullptr;
    }

    const TypeInfoRT *ResolveContainerValueTypeInfo(const ContainerInfo *container)
    {
        if (container == nullptr) {
            return nullptr;
        }
        return ResolveReflectedTypeInfo(container->valueTypeInfo, container->GetValueTypeId());
    }

    const TypeInfoRT *ResolveContainerKeyTypeInfo(const ContainerInfo *container)
    {
        if (container == nullptr) {
            return nullptr;
        }
        return ResolveReflectedTypeInfo(container->keyTypeInfo, container->GetKeyTypeId());
    }

    bool HasCompositeContainer(const ContainerInfo *container)
    {
        return container != nullptr &&
               (container->sequenceView != nullptr || container->fixedArrayView != nullptr ||
                container->optionalView != nullptr || container->associativeView != nullptr);
    }

    Any MakeDefaultReflectedAny(const TypeInfoRT *info)
    {
        if (info == nullptr) {
            return {};
        }
        if (static_cast<bool>(info->registeredId)) {
            if (Any created = MakeAny(info->registeredId); created) {
                return created;
            }
        }
        if (info->newFunc != nullptr && info->deleteFunc != nullptr) {
            void *raw = info->newFunc();
            if (raw == nullptr) {
                return {};
            }
            Any res = Any::Create(info, raw);
            info->deleteFunc(raw);
            return res;
        }
        return {};
    }

    bool CanAssignReflectedValue(const TypeInfoRT *info)
    {
        return info != nullptr &&
               (info->moveAssign != nullptr || info->copyAssign != nullptr || info->move != nullptr || info->copy != nullptr ||
                (info->staticInfo != nullptr && info->staticInfo->isTrivial && info->staticInfo->size > 0));
    }

    bool AssignReflectedValue(const TypeInfoRT *info, void *src, void *dst)
    {
        if (info == nullptr || src == nullptr || dst == nullptr) {
            return false;
        }
        if (src == dst) {
            return true;
        }
        if (info->moveAssign != nullptr) {
            info->moveAssign(src, dst);
            return true;
        }
        if (info->copyAssign != nullptr) {
            info->copyAssign(src, dst);
            return true;
        }
        if (info->move != nullptr) {
            if (info->destructor != nullptr) {
                info->destructor(dst);
            }
            info->move(src, dst);
            return true;
        }
        if (info->copy != nullptr) {
            if (info->destructor != nullptr) {
                info->destructor(dst);
            }
            info->copy(src, dst);
            return true;
        }
        if (info->staticInfo != nullptr && info->staticInfo->isTrivial && info->staticInfo->size > 0) {
            std::memcpy(dst, src, info->staticInfo->size);
            return true;
        }
        return false;
    }

    bool VisitReflectedValue(const TypeInfoRT *info, const void *ptr, ConstReflectionVisitor &visitor, uint32_t maxDepth)
    {
        ReflectionVisitContext rootCtx{};
        const uint32_t         safeMaxDepth = std::min(maxDepth, std::numeric_limits<uint32_t>::max() - 1u);
        return VisitConstInternal(info, ptr, visitor, rootCtx, safeMaxDepth);
    }

    bool VisitReflectedObject(const TypeNode *node, const void *object, ConstReflectionVisitor &visitor, uint32_t maxDepth)
    {
        ReflectionVisitContext rootCtx{};
        const uint32_t         safeMaxDepth = std::min(maxDepth, std::numeric_limits<uint32_t>::max() - 1u);
        return VisitObjectConstInternal(node, object, visitor, rootCtx, safeMaxDepth);
    }

    bool VisitReflectedValueMutable(
        const TypeInfoRT *info, void *ptr, MutableReflectionVisitor &visitor, bool *outModified, uint32_t maxDepth)
    {
        bool                   modified     = false;
        ReflectionVisitContext rootCtx{};
        const uint32_t         safeMaxDepth = std::min(maxDepth, std::numeric_limits<uint32_t>::max() - 1u);
        const bool             ok           = VisitMutableInternal(info, ptr, visitor, rootCtx, modified, safeMaxDepth);
        if (outModified != nullptr) {
            *outModified = modified;
        }
        return ok;
    }

    bool VisitReflectedObjectMutable(
        const TypeNode *node, void *object, MutableReflectionVisitor &visitor, bool *outModified, uint32_t maxDepth)
    {
        bool                   modified     = false;
        ReflectionVisitContext rootCtx{};
        const uint32_t         safeMaxDepth = std::min(maxDepth, std::numeric_limits<uint32_t>::max() - 1u);
        const bool             ok           = VisitObjectMutableInternal(node, object, visitor, rootCtx, modified, safeMaxDepth);
        if (outModified != nullptr) {
            *outModified = modified;
        }
        return ok;
    }

    bool CollectReflectedAssetReferences(const TypeInfoRT                   *info,
                                         const void                         *ptr,
                                         std::vector<AssetProductReference> &out,
                                         uint32_t                            maxDepth)
    {
        if (info == nullptr || ptr == nullptr) {
            return true;
        }
        AssetReferenceCollectorVisitor collector(out);
        return VisitReflectedValue(info, ptr, collector, maxDepth);
    }

    bool CollectReflectedAssetReferences(const TypeNode                     *node,
                                         const void                         *object,
                                         std::vector<AssetProductReference> &out,
                                         uint32_t                            maxDepth)
    {
        if (node == nullptr || object == nullptr) {
            return true;
        }
        AssetReferenceCollectorVisitor collector(out);
        return VisitReflectedObject(node, object, collector, maxDepth);
    }

    bool RemapReflectedAssetReferences(
        const TypeInfoRT *info, void *ptr, const AssetRefRemapFn &remapFn, bool *outModified, uint32_t maxDepth)
    {
        if (info == nullptr || ptr == nullptr) {
            if (outModified != nullptr) {
                *outModified = false;
            }
            return true;
        }
        AssetReferenceRemapperVisitor remapper(remapFn);
        return VisitReflectedValueMutable(info, ptr, remapper, outModified, maxDepth);
    }

    bool RemapReflectedAssetReferences(
        const TypeNode *node, void *object, const AssetRefRemapFn &remapFn, bool *outModified, uint32_t maxDepth)
    {
        if (node == nullptr || object == nullptr) {
            if (outModified != nullptr) {
                *outModified = false;
            }
            return true;
        }
        AssetReferenceRemapperVisitor remapper(remapFn);
        return VisitReflectedObjectMutable(node, object, remapper, outModified, maxDepth);
    }

} // namespace sky
