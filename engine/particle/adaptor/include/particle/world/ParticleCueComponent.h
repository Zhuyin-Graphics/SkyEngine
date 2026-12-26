//
// Created on 2026/12/19.
//

#pragma once

#include <framework/world/Component.h>
#include <particle/world/ParticleComponentData.h>

namespace sky {
    class SerializationContext;
}

namespace sky::particle {

    // Maps domain-neutral WorldSignal tags to ParticleEffect bursts, state windows, or component toggles.
    class ParticleCueComponent final : public ComponentAdaptor<ParticleCueBankData> {
    public:
        COMPONENT_RUNTIME_INFO(ParticleCueComponent)
        static void Reflect(SerializationContext *context);

        void SetEnabled(bool value)
        {
            data.enabled = value;
            NotifyDataChanged("enabled");
        }
        bool IsEnabled() const noexcept
        {
            return data.enabled;
        }
        void SetListenSelf(bool value)
        {
            data.listenSelf = value;
            NotifyDataChanged("listenSelf");
        }
        bool GetListenSelf() const noexcept
        {
            return data.listenSelf;
        }
        void SetListenParentActor(bool value)
        {
            data.listenParentActor = value;
            NotifyDataChanged("listenParentActor");
        }
        bool GetListenParentActor() const noexcept
        {
            return data.listenParentActor;
        }
        void SetListenActor(const Uuid &id)
        {
            data.listenActor = id;
            NotifyDataChanged("listenActor");
        }
        const Uuid &GetListenActor() const noexcept
        {
            return data.listenActor;
        }
        void SetCues(std::vector<ParticleCueEntry> cues)
        {
            data.cues = std::move(cues);
            NotifyDataChanged("cues");
        }
        const std::vector<ParticleCueEntry> &GetCues() const noexcept
        {
            return data.cues;
        }
    };

} // namespace sky::particle
