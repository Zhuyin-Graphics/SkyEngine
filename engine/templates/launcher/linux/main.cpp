//
// Project-owned Linux launcher entry.
//

#include <framework/platform/PlatformBase.h>
#include <framework/application/GameApplication.h>
#include <framework/application/XRApplication.h>

#include <core/cmdline/CmdParser.h>

using namespace sky;

int main(int argc, char **argv)
{
    sky::Platform *platform = sky::Platform::Get();
    if (!platform->Init({})) {
        return -1;
    }

    CmdOptions options("SkyEngine Launcher", "SkyEngine Launcher");
    options.allow_unrecognised_options();
    options.add_options()("a, app", "app mode", CmdValue<std::string>());
    const auto        result   = options.parse(argc, argv);
    const std::string appMode  = result.count("app") != 0u ? result["app"].as<std::string>() : std::string();
    const bool        isXRMode = appMode == "xr";

    if (isXRMode) {
        sky::XRApplication app;
        if (app.Init(argc, argv)) {
            app.Mainloop();
        }
    } else {
        sky::GameApplication app;
        if (app.Init(argc, argv)) {
            app.Mainloop();
        }
    }

    return 0;
}
