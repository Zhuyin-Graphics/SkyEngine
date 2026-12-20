//
// Created by blues on 2025/7/7.
//

#include <framework/world/Component.h>

#include <framework/world/Actor.h>
#include <framework/world/ComponentFactory.h>
#include <framework/world/World.h>

#include <algorithm>
#include <cstring>

namespace sky {
    namespace {
        constexpr uint32_t MAX_ASSET_REF_DEPTH = 16u;

        void AppendUniqueAssetRef(const Uuid &id, std::string type, std::vector<ComponentAssetReference> &out)
        {
            if (type.empty() || !id)
                return;
            const bool exists = std::any_of(out.begin(), out.end(), [&](const ComponentAssetReference &ref) {
                return ref.uuid == id && ref.type == type;
            });
            if (!exists)
                out.push_back({id, std::move(type)});
        }

        std::string ReadAssetTypeProperty(const serialize::TypeMemberNode &member)
        {
            const auto kind = member.properties.find(static_cast<uint32_t>(CommonPropertyKey::ASSET_TYPE));
            if (kind == member.properties.end())
                return {};
            const auto *kindInfo = kind->second.Info();
            if (kindInfo && kindInfo->registeredId == TypeInfo<std::string>::RegisteredId())
                return *kind->second.GetAsConst<std::string>();
            if (kindInfo && kindInfo->registeredId == TypeInfo<std::string_view>::RegisteredId())
                return std::string(*kind->second.GetAsConst<std::string_view>());
            return {};
        }

        void CollectReflectedAssetReferences(const TypeNode *node, void *object, std::vector<ComponentAssetReference> &out, uint32_t depth = 0u)
        {
            if (!node || !object || depth > MAX_ASSET_REF_DEPTH)
                return;
            for (const auto &[name, member] : node->members) {
                const std::string assetType = ReadAssetTypeProperty(member);
                if (!assetType.empty()) {
                    const auto  value = member.getterConstFn ? member.getterConstFn(object) : member.getterFn ? member.getterFn(object) : Any{};
                    const auto *id    = value.Info() && value.Info()->registeredId == TypeInfo<Uuid>::RegisteredId() ? value.GetAsConst<Uuid>() : nullptr;
                    if (id && *id) {
                        AppendUniqueAssetRef(*id, assetType, out);
                        continue;
                    }
                }

                if (!member.info)
                    continue;
                void *memberPtr = member.addressFn ? member.addressFn(object) : nullptr;
                if (!memberPtr)
                    continue;

                const ContainerInfo *cInfo = member.info->containerInfo;
                if (cInfo != nullptr) {
                    const TypeInfoRT *elemInfo = cInfo->valueTypeInfo;
                    const TypeNode   *elemNode = elemInfo ? GetTypeNode(elemInfo) : GetTypeNode(cInfo->GetValueTypeId());
                    if (elemInfo == nullptr && elemNode != nullptr)
                        elemInfo = elemNode->info;
                    const bool elemIsUuid = elemInfo != nullptr && elemInfo->registeredId == TypeInfo<Uuid>::RegisteredId();

                    const auto visitElem = [&](const void *elemPtr) {
                        if (!elemPtr)
                            return;
                        if (elemIsUuid && !assetType.empty()) {
                            AppendUniqueAssetRef(*static_cast<const Uuid *>(elemPtr), assetType, out);
                        } else if (elemNode != nullptr && !elemNode->members.empty()) {
                            CollectReflectedAssetReferences(elemNode, const_cast<void *>(elemPtr), out, depth + 1u);
                        }
                    };

                    if (cInfo->sequenceView != nullptr) {
                        const size_t count = cInfo->sequenceView->Count(memberPtr);
                        for (size_t i = 0; i < count; ++i)
                            visitElem(cInfo->sequenceView->GetConstByIndex(memberPtr, i));
                    } else if (cInfo->fixedArrayView != nullptr) {
                        const size_t count = cInfo->fixedArrayView->Count();
                        for (size_t i = 0; i < count; ++i)
                            visitElem(cInfo->fixedArrayView->GetConstByIndex(memberPtr, i));
                    } else if (cInfo->optionalView != nullptr && cInfo->optionalView->HasValue(memberPtr)) {
                        visitElem(cInfo->optionalView->GetConstValue(memberPtr));
                    }
                    continue;
                }

                if (const auto *nestedNode = GetTypeNode(member.info); nestedNode != nullptr && !nestedNode->members.empty()) {
                    CollectReflectedAssetReferences(nestedNode, memberPtr, out, depth + 1u);
                }
            }
        }
    } // namespace

    void CollectPersistentAssetReferences(const TypeInfoRT *dataType, const void *data, std::vector<ComponentAssetReference> &out)
    {
        if (!dataType || !data || !dataType->registeredId)
            return;
        CollectReflectedAssetReferences(GetTypeNode(dataType->registeredId), const_cast<void *>(data), out);
    }

    bool CopyPersistentDataValue(const TypeInfoRT *dataType, const void *src, void *dst)
    {
        if (!dataType || !src || !dst)
            return false;
        if (src == dst)
            return true;
        if (dataType->copy != nullptr) {
            if (dataType->destructor != nullptr) {
                dataType->destructor(dst);
            }
            dataType->copy(src, dst);
            return true;
        }
        if (dataType->staticInfo != nullptr && dataType->staticInfo->isTrivial) {
            std::memcpy(dst, src, dataType->staticInfo->size);
            return true;
        }
        return false;
    }

    void ComponentBase::CollectAssetReferences(std::vector<ComponentAssetReference> &out) const
    {
        CollectPersistentAssetReferences(GetPersistentDataType(), GetPersistentData(), out);
        CollectReflectedAssetReferences(GetTypeNode(GetTypeId()), const_cast<ComponentBase *>(this)->GetReflectedObject(), out);
    }

    bool ComponentBase::ValidatePersistentData(const void *candidate, std::string &error) const
    {
        if (!candidate) {
            error = "Persistent data candidate is null";
            return false;
        }
        if (const auto validator = ComponentFactory::Get()->GetPersistentDataValidator(GetTypeId())) {
            return validator(candidate, error);
        }
        return true;
    }

    bool ComponentBase::ApplyPersistentData(const void *candidate, std::string &error, std::string_view fieldName)
    {
        const auto *dataType = GetPersistentDataType();
        void       *dst      = GetPersistentData();
        if (!dataType || !dst) {
            error = "Component does not expose persistent data";
            return false;
        }
        if (!ValidatePersistentData(candidate, error)) {
            return false;
        }
        if (!CopyPersistentDataValue(dataType, candidate, dst)) {
            error = "Persistent data type is not copyable";
            return false;
        }
        NotifyDataChanged(fieldName);
        return true;
    }

    bool ComponentBase::SetPersistentField(std::string_view fieldName, const Any &value, std::string *error)
    {
        auto fail = [&](std::string msg) {
            if (error != nullptr) {
                *error = std::move(msg);
            }
            return false;
        };
        if (fieldName.empty() || !value.Info() || !value.Data()) {
            return fail("Invalid field name or value");
        }
        const auto *dataType = GetPersistentDataType();
        void       *dataPtr  = GetPersistentData();
        const auto *dataNode = (dataType && dataType->registeredId) ? GetTypeNode(dataType->registeredId) : nullptr;
        if (dataNode && dataPtr) {
            if (const auto field = dataNode->members.find(fieldName); field != dataNode->members.end()) {
                if (!field->second.info || field->second.info->registeredId != value.Info()->registeredId || !field->second.setterFn) {
                    return fail("Field type mismatch or member is read-only");
                }
                Any candidate = Any::Create(dataType, dataPtr);
                if (!candidate || !field->second.setterFn(candidate.Data(), value.Data())) {
                    return fail("Failed to apply value to persistent data copy");
                }
                std::string applyError;
                if (!ApplyPersistentData(candidate.Data(), applyError, fieldName)) {
                    return fail(std::move(applyError));
                }
                return true;
            }
        }
        // Fallback for legacy components whose members are still reflected on the component type.
        const auto *compNode = GetTypeNode(GetTypeId());
        void       *compPtr  = GetReflectedObject();
        if (compNode && compPtr) {
            if (const auto field = compNode->members.find(fieldName); field != compNode->members.end()) {
                if (!field->second.info || field->second.info->registeredId != value.Info()->registeredId || !field->second.setterFn) {
                    return fail("Field type mismatch or member is read-only");
                }
                if (!field->second.setterFn(compPtr, value.Data())) {
                    return fail("Component setter rejected value");
                }
                return true;
            }
        }
        return fail("Unknown component field: " + std::string(fieldName));
    }

    void ComponentBase::NotifyDataChanged(std::string_view fieldName)
    {
        OnDataChanged(fieldName);
        if (actor != nullptr && actor->GetWorld() != nullptr) {
            ComponentChangeEvent::BroadCast(actor->GetWorld(), &IComponentChangeEvent::OnComponentDataChanged, *this, fieldName);
        }
    }

    void ComponentBase::SaveJson(JsonOutputArchive &archive) const
    {
        archive.StartObject();
        archive.EndObject();
    }

    void ComponentBase::LoadJson(JsonInputArchive &archive)
    {
    }

} // namespace sky
