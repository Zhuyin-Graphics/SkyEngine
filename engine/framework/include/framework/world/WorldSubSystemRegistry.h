//
// Created on 2026/10/07.
//

#pragma once

#include <core/environment/Singleton.h>
#include <framework/asset/AssetProduct.h>
#include <framework/world/World.h>
#include <framework/world/WorldDesc.h>

#include <functional>
#include <memory>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace sky {

    // Creates a subsystem for a world from an optional reflected config.
    using WorldSubSystemFactory = std::function<std::unique_ptr<IWorldSubSystem>(World &world, const Any &config)>;

    struct WorldSubSystemRegistration {
        WorldSubSystemFactory                                      factory;
        const TypeInfoRT                                          *configType = nullptr;
        std::function<Any()>                                       makeDefaultConfig;
        std::function<bool(const Any &config, std::string &error)> validate;
    };
    using WorldSubSystemRegistrationPtr = std::shared_ptr<const WorldSubSystemRegistration>;

    // Process-wide registration owner is shared across module DLLs through Environment.
    class WorldSubSystemRegistry : public Singleton<WorldSubSystemRegistry> {
    public:
        static WorldSubSystemRegistry &Get()
        {
            return *Singleton<WorldSubSystemRegistry>::Get();
        }

        // Duplicate names are rejected; only a successful registrant may unregister.
        bool Register(const Name &name, WorldSubSystemRegistration registration);
        // Metadata owners register once; schemas never provide a runtime subsystem factory.
        bool RegisterPersistentSchema(const Name &name, WorldSubSystemRegistration schema);
        bool RegisterConfiglessPersistentSchema(const Name &name);

        template <typename ConfigT>
        bool RegisterPersistentSchema(const Name &name,
                                      std::function<bool(const ConfigT &, std::string &)> validator = {},
                                      bool allowEmpty                                              = false)
        {
            WorldSubSystemRegistration schema;
            schema.configType        = TypeInfo<ConfigT>::RtInfo();
            schema.makeDefaultConfig = []() { return Any(std::in_place_type<ConfigT>); };
            schema.validate          = [validator = std::move(validator), allowEmpty](const Any &config, std::string &error) {
                if (!config && allowEmpty) {
                    const ConfigT defaults{};
                    error.clear();
                    return validator ? validator(defaults, error) : true;
                }
                const auto *typed = config.GetAsConst<ConfigT>();
                if (typed == nullptr) {
                    error = "Subsystem config type mismatch";
                    return false;
                }
                return validator ? validator(*typed, error) : true;
            };
            return RegisterPersistentSchema(name, std::move(schema));
        }

        bool RegisterConfiglessWithSchema(const Name &name, std::function<std::unique_ptr<IWorldSubSystem>(World &)> factory)
        {
            WorldSubSystemRegistration registration;
            if (const auto schema = GetPersistentSchema(name, false)) {
                registration = *schema;
            } else {
                registration.validate = [](const Any &config, std::string &error) {
                    if (config) {
                        error = "Subsystem does not accept configuration";
                        return false;
                    }
                    return true;
                };
            }
            registration.factory = [factory = std::move(factory)](World &world, const Any &) -> std::unique_ptr<IWorldSubSystem> {
                return factory ? factory(world) : nullptr;
            };
            return Register(name, std::move(registration));
        }

        template <typename ConfigT>
        bool RegisterWithSchema(const Name                                                               &name,
                                std::function<std::unique_ptr<IWorldSubSystem>(World &, const ConfigT &)> factory,
                                std::function<bool(const ConfigT &, std::string &)>                       fallbackValidator = {},
                                bool                                                                      allowEmpty        = true)
        {
            WorldSubSystemRegistration registration;
            if (const auto schema = GetPersistentSchema(name, false)) {
                registration = *schema;
            } else {
                registration.configType        = TypeInfo<ConfigT>::RtInfo();
                registration.makeDefaultConfig = []() { return Any(std::in_place_type<ConfigT>); };
                registration.validate = [validator = std::move(fallbackValidator), allowEmpty](const Any &config, std::string &error) {
                    if (!config && allowEmpty) {
                        const ConfigT defaults{};
                        error.clear();
                        return validator ? validator(defaults, error) : true;
                    }
                    const auto *typed = config.GetAsConst<ConfigT>();
                    if (typed == nullptr) {
                        error = "Subsystem config type mismatch";
                        return false;
                    }
                    return validator ? validator(*typed, error) : true;
                };
            }
            registration.factory = [factory = std::move(factory)](World &world, const Any &config) -> std::unique_ptr<IWorldSubSystem> {
                if (!factory) {
                    return nullptr;
                }
                if (const auto *typed = config.GetAsConst<ConfigT>()) {
                    return factory(world, *typed);
                }
                const ConfigT defaults{};
                return factory(world, defaults);
            };
            return Register(name, std::move(registration));
        }

        void Unregister(const Name &name);
        bool IsRegistered(const Name &name) const;

        WorldSubSystemRegistrationPtr GetRegistration(const Name &name) const;
        WorldSubSystemRegistrationPtr GetPersistentSchema(const Name &name, bool allowRuntimeFallback = true) const;

        // Returns nullptr when the name is not registered.
        std::unique_ptr<IWorldSubSystem> Create(const Name &name, World &world, const Any &config) const;

        std::vector<Name> GetNames() const;

        // Test-only: drops runtime registrations; process-owned schemas remain registered.
        void Clear();

    private:
        friend class Singleton<WorldSubSystemRegistry>;
        WorldSubSystemRegistry() = default;

        mutable std::shared_mutex                               mutex;
        std::unordered_map<Name, WorldSubSystemRegistrationPtr> registrations;
        std::unordered_map<Name, WorldSubSystemRegistrationPtr> persistentSchemas;
    };

} // namespace sky
