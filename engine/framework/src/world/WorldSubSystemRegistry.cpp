//
// Created on 2026/10/07.
//

#include <framework/world/WorldSubSystemRegistry.h>

#include <core/logger/Logger.h>
#include <framework/serialization/ReflectionVisitor.h>

#include <algorithm>
#include <mutex>

static const char *TAG = "WorldSubSystemRegistry";

namespace sky {

    namespace {
        bool ValidDefault(const WorldSubSystemRegistration &registration)
        {
            if (registration.configType && !registration.makeDefaultConfig)
                return false;
            const Any value = registration.makeDefaultConfig ? registration.makeDefaultConfig() : Any{};
            if (registration.configType ? value.Info() != registration.configType : bool(value))
                return false;
            std::string error;
            return !registration.validate || registration.validate(value, error);
        }
        bool Compatible(const WorldSubSystemRegistration &runtime, const WorldSubSystemRegistration &schema)
        {
            return runtime.configType == schema.configType && bool(runtime.makeDefaultConfig) == bool(schema.makeDefaultConfig) &&
                   ValidDefault(runtime) && ValidDefault(schema);
        }
    } // namespace

    bool WorldSubSystemRegistry::Register(const Name &name, WorldSubSystemRegistration registration)
    {
        if (registration.factory == nullptr) {
            return false;
        }
        std::unique_lock<std::shared_mutex> lock(mutex);
        const auto                          it = registrations.find(name);
        if (it != registrations.end()) {
            LOG_E(TAG, "world subsystem '%.*s' already has an owner", static_cast<int>(name.GetStr().size()), name.GetStr().data());
            return false;
        }
        const auto schema = persistentSchemas.find(name);
        if (schema != persistentSchemas.end() && !Compatible(registration, *schema->second)) {
            LOG_E(TAG, "world subsystem '%.*s' conflicts with its persistent schema", static_cast<int>(name.GetStr().size()), name.GetStr().data());
            return false;
        }
        registrations.emplace(name, std::make_shared<const WorldSubSystemRegistration>(std::move(registration)));
        return true;
    }

    bool WorldSubSystemRegistry::RegisterPersistentSchema(const Name &name, WorldSubSystemRegistration schema)
    {
        if (name.GetStr().empty() || schema.factory || !ValidDefault(schema)) {
            return false;
        }
        std::unique_lock<std::shared_mutex> lock(mutex);
        if (persistentSchemas.contains(name)) {
            return false;
        }
        const auto runtime = registrations.find(name);
        if (runtime != registrations.end() && !Compatible(*runtime->second, schema)) {
            return false;
        }
        persistentSchemas.emplace(name, std::make_shared<const WorldSubSystemRegistration>(std::move(schema)));
        return true;
    }

    bool WorldSubSystemRegistry::RegisterConfiglessPersistentSchema(const Name &name)
    {
        WorldSubSystemRegistration schema;
        schema.validate = [](const Any &config, std::string &error) {
            if (config) {
                error = "Subsystem does not accept configuration";
                return false;
            }
            return true;
        };
        return RegisterPersistentSchema(name, std::move(schema));
    }

    void WorldSubSystemRegistry::Unregister(const Name &name)
    {
        WorldSubSystemRegistrationPtr removed;
        {
            std::unique_lock<std::shared_mutex> lock(mutex);
            if (const auto it = registrations.find(name); it != registrations.end()) {
                removed = std::move(it->second);
                registrations.erase(it);
            }
        }
    }

    bool WorldSubSystemRegistry::IsRegistered(const Name &name) const
    {
        std::shared_lock<std::shared_mutex> lock(mutex);
        return registrations.find(name) != registrations.end();
    }

    WorldSubSystemRegistrationPtr WorldSubSystemRegistry::GetRegistration(const Name &name) const
    {
        std::shared_lock<std::shared_mutex> lock(mutex);
        const auto                          it = registrations.find(name);
        return it != registrations.end() ? it->second : nullptr;
    }

    WorldSubSystemRegistrationPtr WorldSubSystemRegistry::GetPersistentSchema(const Name &name, bool allowRuntimeFallback) const
    {
        std::shared_lock<std::shared_mutex> lock(mutex);
        if (const auto it = persistentSchemas.find(name); it != persistentSchemas.end()) {
            return it->second;
        }
        if (allowRuntimeFallback) {
            if (const auto rIt = registrations.find(name); rIt != registrations.end()) {
                return rIt->second;
            }
        }
        return nullptr;
    }

    std::unique_ptr<IWorldSubSystem> WorldSubSystemRegistry::Create(const Name &name, World &world, const Any &config) const
    {
        WorldSubSystemRegistrationPtr registration;
        {
            std::shared_lock<std::shared_mutex> lock(mutex);
            const auto                          it = registrations.find(name);
            if (it == registrations.end()) {
                return nullptr;
            }
            registration = it->second;
        }
        return registration && registration->factory ? registration->factory(world, config) : nullptr;
    }

    std::vector<Name> WorldSubSystemRegistry::GetNames() const
    {
        std::vector<Name> names;
        {
            std::shared_lock<std::shared_mutex> lock(mutex);
            names.reserve(registrations.size());
            for (const auto &[name, registration] : registrations) {
                (void)registration;
                names.push_back(name);
            }
        }
        // Deterministic order for UI listings (registrations live in a hash map).
        std::sort(names.begin(), names.end(), [](const Name &a, const Name &b) { return a.GetStr() < b.GetStr(); });
        return names;
    }

    void WorldSubSystemRegistry::Clear()
    {
        std::unordered_map<Name, WorldSubSystemRegistrationPtr> removed;
        {
            std::unique_lock<std::shared_mutex> lock(mutex);
            removed.swap(registrations);
        }
    }

} // namespace sky
