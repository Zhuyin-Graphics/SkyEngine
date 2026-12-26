//
// Created by blues on 2026/10/2.
//

#include <framework/asset/JsonLines.h>

#include "AssetIoInternal.h"

namespace sky {

    AssetFileWriteResult SaveAtomic(const FileSystemPtr &fs, const FilePath &path, const std::string &text)
    {
        AssetFileWriteResult result;
        const auto           bytes = std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(text.data()), text.size());
        // Preserve failed exclusive-write files for recovery rather than removing unowned paths.
        asset_io::SaveBytesAtomic(fs, path, bytes, &result.status, &result.recovery, "write-temporary", "remove-temporary", false);
        return result;
    }

} // namespace sky
