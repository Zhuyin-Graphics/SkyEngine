#pragma once

#include <framework/world/Component.h>
#include <particle/world/ParticleComponentData.h>

namespace sky::particle {

    class ParticleComponent final : public ComponentAdaptor<ParticleComponentData> {
    public:
        COMPONENT_RUNTIME_INFO(ParticleComponent)
        static void Reflect(SerializationContext *context);

        void OnAttachToWorld() override
        {
            attachment = Uuid::Create();
        }
        void OnDetachFromWorld() override
        {
            attachment = {};
        }

        void SetEffect(const Uuid &value)
        {
            data.effect = TaggedAssetRef<"ParticleEffect">(value);
        }
        const Uuid &GetEffect() const
        {
            return data.effect.GetId();
        }
        void SetAutoplay(bool value)
        {
            data.autoplay = value;
        }
        bool GetAutoplay() const
        {
            return data.autoplay;
        }
        void SetVisible(bool value)
        {
            data.visible = value;
        }
        bool GetVisible() const
        {
            return data.visible;
        }
        void SetRateScale(float value)
        {
            data.rateScale = value;
        }
        float GetRateScale() const
        {
            return data.rateScale;
        }
        void SetBudget(uint32_t value)
        {
            data.budget = value;
        }
        uint32_t GetBudget() const
        {
            return data.budget;
        }
        const Uuid &GetAttachment() const
        {
            return attachment;
        }
        void SetCameraRelative(bool value)
        {
            data.cameraRelative = value;
        }
        bool GetCameraRelative() const
        {
            return data.cameraRelative;
        }
        void SetCameraOffset(const Vector3 &value)
        {
            data.cameraOffset = value;
        }
        const Vector3 &GetCameraOffset() const
        {
            return data.cameraOffset;
        }
        void SetUserParamOverrides(std::vector<ParticleUserParamValue> value)
        {
            data.userParamOverrides = std::move(value);
        }
        const std::vector<ParticleUserParamValue> &GetUserParamOverrides() const
        {
            return data.userParamOverrides;
        }

    private:
        Uuid attachment;
    };

} // namespace sky::particle
