//
// Created by blues on 2025/7/7.
//

#include <framework/world/Component.h>

#include <framework/serialization/ReflectionVisitor.h>
#include <framework/world/Actor.h>
#include <framework/world/ComponentFactory.h>
#include <framework/world/World.h>

#include <algorithm>
#include <cstring>

namespace sky {
    namespace {
        void AppendCollectedRefs(const std::vector<AssetProductReference> &collected, std::vector<ComponentAssetReference> &out)
        {
            for (const auto &ref : collected) {
                if (!ref.uuid || ref.type.empty()) {
                    continue;
                }
                bool merged = false;
                for (auto &existing : out) {
                    if (existing.uuid == ref.uuid && existing.type == ref.type) {
                        existing.isSoft = existing.isSoft && ref.isSoft;
                        merged          = true;
                        break;
                    }
                }
                if (!merged) {
                    out.push_back({ref.uuid, ref.type, ref.isSoft});
                }
            }
        }
    } // namespace

    void CollectPersistentAssetReferences(const TypeInfoRT *dataType, const void *data, std::vector<ComponentAssetReference> &out)
    {
        if (!dataType || !data || !dataType->registeredId) {
            return;
        }
        std::vector<AssetProductReference> collected;
        CollectReflectedAssetReferences(dataType, data, collected);
        AppendCollectedRefs(collected, out);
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
        std::vector<AssetProductReference> collected;
        CollectReflectedAssetReferences(GetTypeNode(GetTypeId()), const_cast<ComponentBase *>(this)->GetReflectedObject(), collected);
        AppendCollectedRefs(collected, out);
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
