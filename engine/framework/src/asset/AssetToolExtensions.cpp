//
// Created on 2027/01/02.
//

#include <framework/asset/AssetToolExtensions.h>

#include <algorithm>
#include <utility>

namespace sky {

    bool AssetToolCommandRegistry::RegisterCommand(std::shared_ptr<IAssetToolCommand> command)
    {
        if (!command) {
            return false;
        }
        const std::string_view name    = command->Name();
        const std::string_view trigger = command->TriggerToken();
        const auto             mode    = command->Mode();
        if (name.empty() || trigger.empty() || static_cast<uint32_t>(mode) >= static_cast<uint32_t>(AssetToolCommandMode::END)) {
            return false;
        }
        const std::lock_guard<std::mutex> lock(mutex);
        for (const auto &existing : commands) {
            if (existing->Name() == name || existing->TriggerToken() == trigger) {
                return false;
            }
        }
        commands.push_back(std::move(command));
        return true;
    }

    bool AssetToolCommandRegistry::UnregisterCommand(const std::shared_ptr<IAssetToolCommand> &command)
    {
        if (!command) {
            return false;
        }
        std::shared_ptr<IAssetToolCommand> retired;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            for (auto it = commands.begin(); it != commands.end(); ++it) {
                if (it->get() == command.get() && !it->owner_before(command) && !command.owner_before(*it)) {
                    retired = std::move(*it);
                    commands.erase(it);
                    break;
                }
            }
        }
        return retired != nullptr;
    }

    std::shared_ptr<IAssetToolCommand> AssetToolCommandRegistry::FindCommand(std::string_view name) const
    {
        if (name.empty()) {
            return {};
        }
        const std::lock_guard<std::mutex> lock(mutex);
        for (const auto &entry : commands) {
            if (entry->Name() == name) {
                return entry;
            }
        }
        return {};
    }

    std::shared_ptr<IAssetToolCommand> AssetToolCommandRegistry::FindByTrigger(std::string_view token) const
    {
        if (token.empty()) {
            return {};
        }
        const std::lock_guard<std::mutex> lock(mutex);
        for (const auto &entry : commands) {
            if (entry->TriggerToken() == token) {
                return entry;
            }
        }
        return {};
    }

    std::vector<std::shared_ptr<IAssetToolCommand>> AssetToolCommandRegistry::ListCommands() const
    {
        std::vector<std::shared_ptr<IAssetToolCommand>> snapshot;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            snapshot = commands;
        }
        std::sort(snapshot.begin(), snapshot.end(),
                  [](const auto &a, const auto &b) { return a->Name() < b->Name(); });
        return snapshot;
    }

    bool PackageContributorRegistry::RegisterContributor(std::shared_ptr<IPackageContributor> contributor)
    {
        if (!contributor) {
            return false;
        }
        const std::string_view name = contributor->Name();
        if (name.empty()) {
            return false;
        }
        const std::lock_guard<std::mutex> lock(mutex);
        for (const auto &existing : contributors) {
            if (existing->Name() == name) {
                return false;
            }
        }
        contributors.push_back(std::move(contributor));
        return true;
    }

    bool PackageContributorRegistry::UnregisterContributor(const std::shared_ptr<IPackageContributor> &contributor)
    {
        if (!contributor) {
            return false;
        }
        std::shared_ptr<IPackageContributor> retired;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            for (auto it = contributors.begin(); it != contributors.end(); ++it) {
                if (it->get() == contributor.get() && !it->owner_before(contributor) && !contributor.owner_before(*it)) {
                    retired = std::move(*it);
                    contributors.erase(it);
                    break;
                }
            }
        }
        return retired != nullptr;
    }

    std::shared_ptr<IPackageContributor> PackageContributorRegistry::FindContributor(std::string_view name) const
    {
        if (name.empty()) {
            return {};
        }
        const std::lock_guard<std::mutex> lock(mutex);
        for (const auto &entry : contributors) {
            if (entry->Name() == name) {
                return entry;
            }
        }
        return {};
    }

    std::vector<std::shared_ptr<IPackageContributor>> PackageContributorRegistry::ListContributors() const
    {
        std::vector<std::shared_ptr<IPackageContributor>> snapshot;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            snapshot = contributors;
        }
        std::sort(snapshot.begin(), snapshot.end(),
                  [](const auto &a, const auto &b) { return a->Name() < b->Name(); });
        return snapshot;
    }

    bool PackageContributorRegistry::HasSourceExtensionHandler(std::string_view extension) const
    {
        const auto snapshot = ListContributors();
        for (const auto &contributor : snapshot) {
            if (contributor->HandlesSourceExtension(extension)) {
                return true;
            }
        }
        return false;
    }

    bool PackageContributorRegistry::IsAuxiliarySourcePath(const FileSystemPtr &assetsFs, std::string_view canonicalRelPath) const
    {
        const auto snapshot = ListContributors();
        for (const auto &contributor : snapshot) {
            if (contributor->IsAuxiliarySourcePath(assetsFs, canonicalRelPath)) {
                return true;
            }
        }
        return false;
    }

    bool PackageContributorRegistry::HasSubsystemHandler(std::string_view logicalPrefix) const
    {
        const auto snapshot = ListContributors();
        for (const auto &contributor : snapshot) {
            if (contributor->HandlesSubsystem(logicalPrefix)) {
                return true;
            }
        }
        return false;
    }

    ProductStatus PackageContributorRegistry::ValidateSubsystem(const PackageSubsystemContext &context) const
    {
        const auto snapshot = ListContributors();
        bool       handled  = false;
        for (const auto &contributor : snapshot) {
            if (!contributor->HandlesSubsystem(context.logicalPrefix)) {
                continue;
            }
            handled           = true;
            const auto status = contributor->ValidateSubsystem(context);
            if (!status) {
                return status;
            }
        }
        if (!handled) {
            return {ProductError::InvalidData, "no package contributor registered for subsystem: " + std::string(context.logicalPrefix)};
        }
        return {};
    }

} // namespace sky
