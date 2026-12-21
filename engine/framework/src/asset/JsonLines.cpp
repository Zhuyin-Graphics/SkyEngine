//
// Created by blues on 2026/10/2.
//

#include <framework/asset/JsonLines.h>

#include "AssetIoInternal.h"

namespace sky {

    std::vector<std::string> SplitJsonLines(const std::string &text)
    {
        std::vector<std::string> lines;

        size_t begin = 0;
        while (begin < text.size()) {
            auto end = text.find('\n', begin);
            if (end == std::string::npos) {
                end = text.size();
            }

            auto line = text.substr(begin, end - begin);
            begin     = end + 1;

            auto first = line.find_first_not_of(" \t\r");
            if (first == std::string::npos) {
                continue;
            }
            auto last = line.find_last_not_of(" \t\r");
            lines.emplace_back(line.substr(first, last - first + 1));
        }
        return lines;
    }

    AssetFileWriteResult SaveAtomic(const FileSystemPtr &fs, const FilePath &path, const std::string &text)
    {
        AssetFileWriteResult result;
        const auto           bytes = std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(text.data()), text.size());
        // Preserve failed exclusive-write files for recovery rather than removing unowned paths.
        asset_io::SaveBytesAtomic(fs, path, bytes, &result.status, &result.recovery, "write-temporary", "remove-temporary", false);
        return result;
    }

} // namespace sky
