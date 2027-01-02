//
// Created on 2027/01/02.
//

#pragma once

#include <core/environment/Singleton.h>
#include <core/file/FileSystem.h>
#include <framework/asset/AssetProduct.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace sky {

    enum class AssetToolCommandMode : uint32_t {
        METADATA_ONLY = 0,
        FULL_DEVELOP  = 1,
        END,
    };

    struct AssetToolCommandContext {
        std::vector<std::string> args;
        std::filesystem::path    engineDir;
        std::filesystem::path    projectDir;
        std::string              resolvedCookTarget;
        std::string              presetName;
    };

    class IAssetToolCommand {
    public:
        virtual ~IAssetToolCommand() = default;

        virtual std::string_view     Name() const         = 0;
        virtual std::string_view     TriggerToken() const = 0;
        virtual AssetToolCommandMode Mode() const         = 0;
        virtual bool                 SupportsPostCookChaining() const
        {
            return false;
        }
        virtual ProductStatus Execute(const AssetToolCommandContext &context) const = 0;
    };

    // Process-wide cross-DLL command registry; retired command handles are destroyed outside mutex.
    class AssetToolCommandRegistry final : public Singleton<AssetToolCommandRegistry> {
        friend class Singleton<AssetToolCommandRegistry>;

    public:
        bool                                            RegisterCommand(std::shared_ptr<IAssetToolCommand> command);
        bool                                            UnregisterCommand(const std::shared_ptr<IAssetToolCommand> &command);
        std::shared_ptr<IAssetToolCommand>              FindCommand(std::string_view name) const;
        std::shared_ptr<IAssetToolCommand>              FindByTrigger(std::string_view token) const;
        std::vector<std::shared_ptr<IAssetToolCommand>> ListCommands() const;

    private:
        AssetToolCommandRegistry() = default;

        mutable std::mutex                              mutex;
        std::vector<std::shared_ptr<IAssetToolCommand>> commands;
    };

    struct PackageSubsystemContext {
        std::string_view logicalPrefix;
        FileSystemPtr    fs;
        std::string_view expectedPlatform;
        bool             verifyFiles = true;
        bool             shipping    = false;
    };

    class IPackageContributor {
    public:
        virtual ~IPackageContributor() = default;

        virtual std::string_view Name() const = 0;
        virtual bool             HandlesSourceExtension(std::string_view extension) const
        {
            (void)extension;
            return false;
        }
        virtual bool IsAuxiliarySourcePath(const FileSystemPtr &assetsFs, std::string_view canonicalRelPath) const
        {
            (void)assetsFs;
            (void)canonicalRelPath;
            return false;
        }
        virtual bool HandlesSubsystem(std::string_view logicalPrefix) const
        {
            (void)logicalPrefix;
            return false;
        }
        virtual ProductStatus ValidateSubsystem(const PackageSubsystemContext &context) const
        {
            (void)context;
            return {};
        }
    };

    // Process-wide cross-DLL packaging contributor registry; virtual calls run on snapshots outside mutex.
    class PackageContributorRegistry final : public Singleton<PackageContributorRegistry> {
        friend class Singleton<PackageContributorRegistry>;

    public:
        bool                                              RegisterContributor(std::shared_ptr<IPackageContributor> contributor);
        bool                                              UnregisterContributor(const std::shared_ptr<IPackageContributor> &contributor);
        std::shared_ptr<IPackageContributor>              FindContributor(std::string_view name) const;
        std::vector<std::shared_ptr<IPackageContributor>> ListContributors() const;

        bool          HasSourceExtensionHandler(std::string_view extension) const;
        bool          IsAuxiliarySourcePath(const FileSystemPtr &assetsFs, std::string_view canonicalRelPath) const;
        bool          HasSubsystemHandler(std::string_view logicalPrefix) const;
        ProductStatus ValidateSubsystem(const PackageSubsystemContext &context) const;

    private:
        PackageContributorRegistry() = default;

        mutable std::mutex                                mutex;
        std::vector<std::shared_ptr<IPackageContributor>> contributors;
    };

} // namespace sky
