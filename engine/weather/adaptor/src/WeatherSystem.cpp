//
// Created on 2026/11/10.
//

#include <weather/world/WeatherSystem.h>

#include <framework/interface/Interface.h>
#include <framework/world/WorldSubSystemRegistry.h>
#include <weather/WeatherSession.h>
#include <weather/world/WeatherVolumeComponent.h>

#include <cstddef>
#include <unordered_map>
#include <utility>

namespace sky::weather {
    // Entries are removed before their World is destroyed; discovery and mutation are host-thread-only.
    class WeatherWorldProvider final : public Singleton<WeatherWorldProvider>, public IWeatherWorldProvider {
    public:
        struct Entry {
            World                          *world;
            std::shared_ptr<WeatherSession> session;
        };
        WeatherResult<std::shared_ptr<IWeatherSession>> Resolve(const Uuid &id) override
        {
            const auto found = entries.find(id);
            if (!active || found == entries.end())
                return WeatherError{WeatherErrorCode::NOT_READY, "No Weather session for this World"};
            if (found->second.world->GetRuntimeId() != id || found->second.session->GetDiagnostics().stopped) {
                found->second.session->Stop();
                entries.erase(found);
                return WeatherError{WeatherErrorCode::STOPPED, "Weather World identity expired"};
            }
            return std::shared_ptr<IWeatherSession>(found->second.session);
        }
        bool                            active = false;
        std::unordered_map<Uuid, Entry> entries;
    };

    namespace {
        void RemoveSession(const Uuid &id, const std::shared_ptr<WeatherSession> &session)
        {
            if (!session)
                return;
            session->Stop();
            auto      &entries = WeatherWorldProvider::Get()->entries;
            const auto found   = entries.find(id);
            if (found != entries.end() && found->second.session == session)
                entries.erase(found);
        }
    } // namespace

    WeatherStatus WeatherSystem::SetConfig(const WeatherConfig &value)
    {
        if (world)
            return WeatherError{WeatherErrorCode::BUSY, "Rebuild the Weather World to change its configuration"};
        if (const auto error = ValidateWeatherConfig(value))
            return error;
        config = value;
        return {};
    }

    void WeatherSystem::ResetSession()
    {
        RemoveSession(identity, session);
        session.reset();
        identity       = world->GetRuntimeId();
        auto &provider = *WeatherWorldProvider::Get();
        if (!provider.active) {
            lastError = WeatherError{WeatherErrorCode::NOT_READY, "Weather World service is unavailable"};
            return;
        }
        auto next = std::make_shared<WeatherSession>();
        lastError = next->Init(config, identity, ++generation);
        if (lastError)
            return;
        if (!provider.entries.emplace(identity, WeatherWorldProvider::Entry{world, next}).second) {
            next->Stop();
            lastError = WeatherError{WeatherErrorCode::BUSY, "Duplicate Weather World binding"};
            return;
        }
        session = std::move(next);
    }

    void WeatherSystem::OnAttachToWorld(World &value)
    {
        world = &value;
        ResetSession();
    }

    void WeatherSystem::OnDetachFromWorld(World &)
    {
        RemoveSession(identity, session);
        session.reset();
        world   = nullptr;
        running = false;
    }

    void WeatherSystem::OnWorldReset(World &)
    {
        RemoveSession(identity, session);
    }

    void WeatherSystem::StartSimulation()
    {
        running = true;
    }

    void WeatherSystem::StopSimulation()
    {
        running = false;
    }

    void WeatherSystem::PreTick(float time)
    {
        if (!world)
            return;
        if (world->GetRuntimeId() != identity)
            ResetSession();
        if (session) {
            std::vector<WeatherVolume> collected;
            std::vector<WeatherError>  volumeErrors;
            WeatherVolumeRegistry::Get()->CollectVolumes(identity, collected, &volumeErrors);
            WeatherStatus volumeStatus = session->SetVolumes(std::move(collected), false);
            lastError                  = session->Advance(static_cast<double>(time), running);
            if (!lastError && volumeStatus)
                lastError = std::move(volumeStatus);
            else if (!lastError && !volumeErrors.empty())
                lastError = std::move(volumeErrors.front());
        }
    }

    const WeatherStatus &WeatherSystem::GetLastError() const
    {
        return lastError;
    }

    bool RegisterWeatherWorld(std::string &error)
    {
        auto &provider = *WeatherWorldProvider::Get();
        auto *service  = Interface<IWeatherWorldProvider>::Get();
        auto &registry = WorldSubSystemRegistry::Get();
        if (provider.active || service->GetApi() || registry.IsRegistered(Name(WeatherSystem::NAME.data()))) {
            error = "Weather World service already has an owner";
            return false;
        }
        const auto schema = registry.GetPersistentSchema(Name(WeatherSystem::NAME.data()), false);
        if (!schema || schema->configType != TypeInfoObj<WeatherConfig>::Get()->RtInfo() || !schema->makeDefaultConfig || !schema->validate) {
            error = "Weather persistent schema is missing; load Weather.Metadata first";
            return false;
        }
        const bool ok = registry.RegisterWithSchema<WeatherConfig>(
            Name(WeatherSystem::NAME.data()),
            [](World &, const WeatherConfig &cfg) -> std::unique_ptr<IWorldSubSystem> {
                auto system = std::make_unique<WeatherSystem>();
                if (system->SetConfig(cfg))
                    return {};
                return system;
            },
            [](const WeatherConfig &cfg, std::string &reason) {
                const auto result = ValidateWeatherConfig(cfg);
                reason            = result ? result->message : std::string{};
                return !result;
            });
        if (!ok) {
            error = "Weather subsystem registration failed";
            return false;
        }
        provider.active = true;
        service->Register(provider);
        error.clear();
        return true;
    }

    void UnregisterWeatherWorld()
    {
        auto &provider = *WeatherWorldProvider::Get();
        if (!provider.active)
            return;
        provider.active = false;
        auto *service   = Interface<IWeatherWorldProvider>::Get();
        if (service->GetApi() == &provider)
            service->UnRegister();
        WorldSubSystemRegistry::Get().Unregister(Name(WeatherSystem::NAME.data()));
        for (const auto &[id, entry] : provider.entries)
            entry.session->Stop();
        provider.entries.clear();
    }
} // namespace sky::weather
