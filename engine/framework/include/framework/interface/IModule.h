//
// Created by Zach Lee on 2022/3/12.
//

#pragma once

#include <core/environment/Environment.h>
#include <core/platform/Platform.h>
#include <list>
#include <string>
#include <vector>

namespace sky {

    class NativeWindow;

    struct StartArguments {
        std::list<std::string>    values;
        std::vector<const char *> args;
    };

    class IModule {
    public:
        IModule()          = default;
        virtual ~IModule() = default;

        // Called only when the process-owned module definition is created, before its first Init.
        // Runtime sessions and windows consume this metadata; they never register it again.
        virtual void RegisterMeta()
        {
        }

        virtual bool Init(const StartArguments &args)
        {
            return true;
        }

        virtual void Shutdown()
        {
        }
        virtual void Start()
        {
        }

        virtual void PreTick(float delta){};
        virtual void Tick(float delta){};
        virtual void PostTick(float delta){};
    };

} // namespace sky

#define REGISTER_MODULE(name)                                                                                                                        \
    extern "C" SKY_EXPORT sky::IModule *StartModule(sky::Environment *env)                                                                           \
    {                                                                                                                                                \
        sky::Environment::Attach(env);                                                                                                               \
        return new name();                                                                                                                           \
    }                                                                                                                                                \
    extern "C" SKY_EXPORT void StopModule()                                                                                                          \
    {                                                                                                                                                \
        sky::Environment::Detach();                                                                                                                  \
    }

// Static bundling (`SKY_MODULE_STATIC`) exposes a unique `SKY_MODULE_TAG` factory per module to avoid dlopen symbol clashes.
#if defined(SKY_MODULE_STATIC)
    #define SKY_MODULE_CAT_(a, b) a##b
    #define SKY_MODULE_CAT(a, b)  SKY_MODULE_CAT_(a, b)
    #define REGISTER_MODULE_TAGGED(name)                                                                                                             \
        extern "C" SKY_EXPORT sky::IModule *SKY_MODULE_CAT(sky_module_create_, SKY_MODULE_TAG)()                                                     \
        {                                                                                                                                            \
            return new name();                                                                                                                       \
        }                                                                                                                                            \
        extern "C" SKY_EXPORT void SKY_MODULE_CAT(sky_module_destroy_, SKY_MODULE_TAG)(sky::IModule * module)                                        \
        {                                                                                                                                            \
            delete module;                                                                                                                           \
        }
#else
    #define REGISTER_MODULE_TAGGED(name) REGISTER_MODULE(name)
#endif
