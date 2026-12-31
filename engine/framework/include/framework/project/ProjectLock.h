//
// Created on 2026/10/05.
//

#pragma once

#include <core/file/FileSystem.h>
#include <concepts>
#include <filesystem>
#include <string>
#include <type_traits>

namespace sky {

    // Single-editor-instance-per-project advisory OS lock on `<projectDir>/cache/editor.lock`.
    class ProjectLock {
    public:
        ProjectLock() = default;
        ~ProjectLock();

        ProjectLock(const ProjectLock &)            = delete;
        ProjectLock &operator=(const ProjectLock &) = delete;

        static bool IsLockedByAnotherProcess(const std::string &projectDir);

        template <typename PathT>
            requires std::same_as<std::decay_t<PathT>, std::filesystem::path>
        static bool IsLockedByAnotherProcess(const PathT &projectDir)
        {
            return IsLockedByAnotherProcess(projectDir.string());
        }

        template <typename PathT>
            requires std::same_as<std::decay_t<PathT>, FilePath>
        static bool IsLockedByAnotherProcess(const PathT &projectDir)
        {
            return IsLockedByAnotherProcess(projectDir.GetStr());
        }

        // Returns false if `<projectDir>/cache/editor.lock` currently holds an active OS lock.
        bool Acquire(const std::string &projectDir);

        template <typename PathT>
            requires std::same_as<std::decay_t<PathT>, std::filesystem::path>
        bool Acquire(const PathT &projectDir)
        {
            return Acquire(projectDir.string());
        }

        template <typename PathT>
            requires std::same_as<std::decay_t<PathT>, FilePath>
        bool Acquire(const PathT &projectDir)
        {
            return Acquire(projectDir.GetStr());
        }

        void Release();

        bool IsLocked() const noexcept
        {
            return fileLock != nullptr;
        }

    private:
        FileLockPtr fileLock;
        std::string lockedProjectKey;
    };

} // namespace sky
