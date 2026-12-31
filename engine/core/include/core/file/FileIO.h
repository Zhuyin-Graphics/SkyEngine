//
// Created by Zach Lee on 2022/1/16.
//

#pragma once

#include <core/file/FileSystem.h>
#include <cstdint>
#include <string>
#include <vector>

namespace sky {

    void WriteString(const FilePath &path, const std::string &out);

    bool ReadBin(const FilePath &path, std::vector<uint8_t> &out);
    bool ReadString(const FilePath &path, std::string &out);

} // namespace sky
