#include <content/assets/ContentAssetToolExtensions.h>
#include <content/assets/ContentReflection.h>
#include <framework/asset/AssetToolExtensions.h>
#include <framework/interface/IModule.h>
#include <framework/serialization/SerializationContext.h>

#include <memory>

namespace sky::content {
    class ContentMetadata final : public IModule {
    public:
        void RegisterMeta() override
        {
            RegisterContentAssets(SerializationContext::Get());
        }

        bool Init(const StartArguments &args) override
        {
            (void)args;
            sceneExportCommand = CreateContentSceneExportCommand();
            if (!AssetToolCommandRegistry::Get()->RegisterCommand(sceneExportCommand)) {
                sceneExportCommand.reset();
                return false;
            }
            packageContributor = CreateContentPackageContributor();
            if (!PackageContributorRegistry::Get()->RegisterContributor(packageContributor)) {
                AssetToolCommandRegistry::Get()->UnregisterCommand(sceneExportCommand);
                sceneExportCommand.reset();
                packageContributor.reset();
                return false;
            }
            return true;
        }

        void Shutdown() override
        {
            if (packageContributor) {
                PackageContributorRegistry::Get()->UnregisterContributor(packageContributor);
                packageContributor.reset();
            }
            if (sceneExportCommand) {
                AssetToolCommandRegistry::Get()->UnregisterCommand(sceneExportCommand);
                sceneExportCommand.reset();
            }
        }

    private:
        std::shared_ptr<IAssetToolCommand>   sceneExportCommand;
        std::shared_ptr<IPackageContributor> packageContributor;
    };
} // namespace sky::content

REGISTER_MODULE_TAGGED(sky::content::ContentMetadata)
