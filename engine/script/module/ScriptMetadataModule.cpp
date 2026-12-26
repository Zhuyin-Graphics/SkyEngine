//
// Created on 2026/12/15.
//

#include <framework/interface/IModule.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/WorldSubSystemRegistry.h>
#include <script/ScriptComponent.h>
#include <script/ScriptWorldSubSystem.h>

namespace sky::script {

    // Process-unique metadata owner for ScriptComponentData, ScriptPropertyOverride, ScriptComponent, and Script subsystem schema.
    class ScriptMetadataModule final : public IModule {
    public:
        void RegisterMeta() override
        {
            ScriptComponent::Reflect(SerializationContext::Get());

            const bool registered =
                WorldSubSystemRegistry::Get().RegisterConfiglessPersistentSchema(Name(ScriptWorldSubSystem::SUBSYSTEM_NAME));
            SKY_ASSERT(registered);
            (void)registered;
        }
    };

} // namespace sky::script

REGISTER_MODULE_TAGGED(sky::script::ScriptMetadataModule)
