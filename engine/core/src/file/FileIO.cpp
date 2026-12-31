//
// Created by Zach Lee on 2022/1/16.
//

#include <core/file/FileIO.h>

#include <core/file/FileSystem.h>
#include <fstream>

namespace sky {

    void WriteString(const FilePath &path, const std::string &out)
    {
        std::fstream file(path.OpenFStream(std::ios::binary | std::ios::trunc | std::ios::out));
        if (!file.is_open()) {
            return;
        }
        file.write(out.data(), static_cast<std::streamsize>(out.size()));
    }

    bool ReadBin(const FilePath &path, std::vector<uint8_t> &out)
    {
        return NativeFile{path}.ReadBin(out);
    }

    bool ReadString(const FilePath &path, std::string &out)
    {
        return NativeFile{path}.ReadString(out);
    }

} // namespace sky
