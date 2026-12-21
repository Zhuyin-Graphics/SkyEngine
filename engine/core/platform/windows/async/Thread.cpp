//
// Created by blues on 2024/11/23.
//

#include <core/util/String.h>
#include <windows.h>
#include <string>
#include <string_view>

namespace sky::impl {

    void SetCurrentThreadName(const std::string_view &u8Name)
    {
        const std::wstring u16Name = Utf8ToUtf16(std::string(u8Name));
        SetThreadDescription(GetCurrentThread(), u16Name.c_str());
    }
} // namespace sky::impl