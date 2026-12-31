//
// Created on 2026/11/10.
//

#include <editor/core/document/SourceDocumentStorage.h>

#include <core/file/FileSystem.h>
#include <editor/core/asset/AssetCookService.h>
#include <framework/asset/AssetDataBase.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace sky::editor {
    namespace {
        std::filesystem::path Utf8ToFsPath(std::string_view value)
        {
            return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t *>(value.data()), value.size()));
        }
    } // namespace

    SourceDocumentStorage MakeAssetSourceStorage(const Uuid &asset, size_t maxBytes)
    {
        return {[asset, maxBytes](std::string &out) -> FileOperationStatus {
                    std::string path;
                    if (!AssetDataBase::Get()->GetAbsoluteSourcePath(asset, path))
                        return {FileOperationError::InvalidPath, "Asset source is not registered"};
                    std::ifstream stream(Utf8ToFsPath(path), std::ios::binary | std::ios::ate);
                    if (!stream)
                        return {FileOperationError::IOError, "Cannot open asset source"};
                    const auto size = stream.tellg();
                    if (size <= 0 || static_cast<uint64_t>(size) > maxBytes)
                        return {FileOperationError::IOError, "Asset source size is invalid"};
                    std::string text(static_cast<size_t>(size), '\0');
                    stream.seekg(0);
                    if (!stream.read(text.data(), static_cast<std::streamsize>(size)))
                        return {FileOperationError::IOError, "Cannot read complete asset source"};
                    out = std::move(text);
                    return {};
                },
                [asset, maxBytes](std::string_view text) -> FileOperationStatus {
                    if (text.empty() || text.size() > maxBytes)
                        return {FileOperationError::IOError, "Asset source size is invalid"};
                    const auto result = AssetDataBase::Get()->WriteSource(asset, text);
                    return result ? FileOperationStatus{} : FileOperationStatus{result.status.error, result.Describe()};
                },
                [](const Uuid &id) { AssetCookService::Get()->RequestCook(id); }};
    }
} // namespace sky::editor
