//
// Created on 2026/12/21.
//

#include <water/editor/WaterEditorService.h>

#include <core/logger/Logger.h>
#include <editor/core/extension/EditorExtensionRegistry.h>
#include <framework/interface/IModule.h>

namespace sky::water {
    class WaterEditorExtension final : public editor::EditorExtension {
    public:
        explicit WaterEditorExtension(std::shared_ptr<WaterEditorService> value) : service(std::move(value))
        {
        }
        const char *GetName() const override
        {
            return "WaterEditor";
        }
        void Register() override
        {
            if (!service->IsActive())
                return;
            if (!service->Register())
                LOG_E("WaterEditor", "Editor action registration failed");
        }
        void Unregister() override
        {
            service->Unregister();
        }

    private:
        std::shared_ptr<WaterEditorService> service;
    };

    class WaterEditorModule final : public IModule {
    public:
        bool Init(const StartArguments &) override
        {
            service        = std::make_shared<WaterEditorService>();
            auto extension = std::make_unique<WaterEditorExtension>(service);
            editor::EditorExtensionRegistry::Get()->Add(std::move(extension));
            return true;
        }
        void Shutdown() override
        {
            if (service)
                service->Deactivate();
            service.reset();
        }

    private:
        std::shared_ptr<WaterEditorService> service;
    };
} // namespace sky::water
REGISTER_MODULE_TAGGED(sky::water::WaterEditorModule)
