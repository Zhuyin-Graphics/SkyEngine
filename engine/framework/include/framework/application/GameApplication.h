//
// Created by Zach Lee on 2022/9/25.
//

#pragma once

#include <core/file/FileSystem.h>
#include <core/template/ReferenceObject.h>
#include <framework/application/Application.h>
#include <framework/project/ProjectDescriptor.h>
#include <framework/window/NativeWindow.h>
#include <framework/world/IGameWorld.h>

#include <string>

namespace sky {

    // Opens configs/modules_game.json; Shipping sets allowWorkOverride=false to prevent loose/user shadowing.
    FilePtr OpenGameConfig(const FileSystemPtr &workFs, const FileSystemPtr &bundleFs, bool allowWorkOverride = true);

    class GameApplication : public Application, public IGameWorld {
    public:
        GameApplication();
        ~GameApplication() override;

        bool Init(int argc, char **argv) override;
        bool PreInit() override;
        void PostInit() override;

        void   PreTick() override;
        void   Tick(float delta) override;
        World *GetWorld() const override;

        NativeWindow *GetWindow() const
        {
            return nativeWindow.get();
        }

        void *GetMainWindowHandle() const override;

    protected:
        // Parses `--project <path>`; when present the project directory becomes the
        // work file system (its configs/ and assets/) and its modules are loaded.
        void ParseStartArgs() override;

    private:
        bool LoadConfigs() override;
        bool InitStartupData() override;
        void OnShutdown() override;
        bool LoadDefaultWorld();
        void ReleaseWorld();

        std::unique_ptr<NativeWindow> nativeWindow;
        uint32_t                      width  = 1024;
        uint32_t                      height = 1024;

        FileSystemPtr     workFs;
        ProjectDescriptor project;
        bool              hasProject = false;
        std::string       defaultScene;
        CounterPtr<World> world;
        bool              worldReady   = false;
        bool              worldStarted = false;
    };

} // namespace sky
