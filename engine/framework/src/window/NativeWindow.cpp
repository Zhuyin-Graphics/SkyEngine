//
// Created by Zach Lee on 2021/11/11.
//


#include <framework/window/NativeWindow.h>
#include <core/platform/Platform.h>
#include <framework/platform/PlatformBase.h>
#include <framework/window/NativeWindowManager.h>

namespace sky {

    NativeWindow::NativeWindow()
    {
    }

    NativeWindow::~NativeWindow()
    {
        NativeWindowManager::Get()->UnRegister(this);
    }

    NativeWindow *NativeWindow::Create(const Descriptor &desc)
    {
        auto *platform = Platform::Get();
        return platform != nullptr ? platform->CreateNativeWindow(desc) : nullptr;
    }

    void *NativeWindow::GetNativeHandle() const
    {
        return winHandle;
    }

    void NativeWindow::SetID(WindowID id)
    {
        SKY_ASSERT(winID == INVALID_WIN_ID);
        winID = id;
    }

} // namespace sky