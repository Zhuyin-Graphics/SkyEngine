#include <aurora/adaptor/assets/AuroraAssetReflection.h>
#include <aurora/adaptor/assets/AuroraAssetToolExtensions.h>
#include <framework/asset/AssetToolExtensions.h>
#include <framework/interface/IModule.h>
#include <framework/serialization/SerializationContext.h>

#include <memory>

namespace sky::aurora {
    class AuroraMetadataModule final : public IModule {
    public:
        void RegisterMeta() override
        {
            RegisterAuroraAssetTypes(SerializationContext::Get());
        }

        bool Init(const StartArguments &args) override
        {
            (void)args;
            shaderUsageCommand = CreateAuroraShaderUsageCommand();
            if (!AssetToolCommandRegistry::Get()->RegisterCommand(shaderUsageCommand)) {
                shaderUsageCommand.reset();
                return false;
            }
            packageContributor = CreateAuroraPackageContributor();
            if (!PackageContributorRegistry::Get()->RegisterContributor(packageContributor)) {
                AssetToolCommandRegistry::Get()->UnregisterCommand(shaderUsageCommand);
                shaderUsageCommand.reset();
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
            if (shaderUsageCommand) {
                AssetToolCommandRegistry::Get()->UnregisterCommand(shaderUsageCommand);
                shaderUsageCommand.reset();
            }
        }

    private:
        std::shared_ptr<IAssetToolCommand>   shaderUsageCommand;
        std::shared_ptr<IPackageContributor> packageContributor;
    };
} // namespace sky::aurora

REGISTER_MODULE_TAGGED(sky::aurora::AuroraMetadataModule)
