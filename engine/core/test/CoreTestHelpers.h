//
// Shared header-only test utilities (temp directories, file I/O, byte diffing) for C++ tests.
//

#pragma once

#include <core/file/FileSystem.h>
#include <core/util/Uuid.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sky_test {

    struct ScopedTempDir {
        std::filesystem::path root;

        explicit ScopedTempDir(std::string_view prefix = "sky_test")
        {
            std::error_code ec;
            const auto      base = std::filesystem::temp_directory_path(ec);
            EXPECT_FALSE(ec);
            root = base / (std::string(prefix) + "-" + sky::Uuid::Create().ToString());
            std::filesystem::create_directories(sky::ToNativeFsPath(root), ec);
            EXPECT_FALSE(ec);
        }

        ScopedTempDir(const ScopedTempDir &)            = delete;
        ScopedTempDir &operator=(const ScopedTempDir &) = delete;

        ~ScopedTempDir()
        {
            if (root.empty()) {
                return;
            }
            std::error_code       ec;
            std::filesystem::path target = root;
#if defined(_WIN32)
            // Prefix with \\?\ so recursive remove_all succeeds even with >260-char descendants.
            const auto absRoot = std::filesystem::absolute(root, ec);
            if (!ec) {
                auto normalized = absRoot.lexically_normal();
                normalized.make_preferred();
                auto native = normalized.native();
                if (!native.starts_with(L"\\\\?\\")) {
                    if (native.starts_with(L"\\\\")) {
                        native = std::wstring(L"\\\\?\\UNC\\") + native.substr(2u);
                    } else {
                        native = std::wstring(L"\\\\?\\") + native;
                    }
                }
                target = std::filesystem::path(std::move(native));
            }
            ec.clear();
#else
            target = sky::ToNativeFsPath(root);
#endif
            std::filesystem::remove_all(target, ec);
            EXPECT_FALSE(ec);
        }
    };

    inline bool WriteRawBytes(const std::filesystem::path &path, std::span<const uint8_t> bytes)
    {
        std::error_code ec;
        const auto      parent = path.parent_path();
        if (!parent.empty()) {
            std::filesystem::create_directories(sky::ToNativeFsPath(parent), ec);
            if (ec) {
                return false;
            }
        }
        std::ofstream out(sky::ToNativeFsPath(path), std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return false;
        }
        if (!bytes.empty()) {
            out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        }
        return static_cast<bool>(out);
    }

    inline bool WriteTextFile(const std::filesystem::path &path, std::string_view text)
    {
        return WriteRawBytes(path, std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(text.data()), text.size()));
    }

    inline bool ReadRawBytes(const std::filesystem::path &path, std::vector<uint8_t> &out)
    {
        std::ifstream in(sky::ToNativeFsPath(path), std::ios::binary | std::ios::ate);
        if (!in.is_open()) {
            return false;
        }
        const auto pos = in.tellg();
        if (pos < 0) {
            return false;
        }
        out.resize(static_cast<size_t>(pos));
        in.seekg(0, std::ios::beg);
        if (!out.empty()) {
            in.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(out.size()));
        }
        return static_cast<bool>(in);
    }

    inline bool ReadTextFile(const std::filesystem::path &path, std::string &out)
    {
        std::vector<uint8_t> bytes;
        if (!ReadRawBytes(path, bytes)) {
            return false;
        }
        out.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        return true;
    }

    inline bool FlipByteInFile(const std::filesystem::path &path, size_t offset, uint8_t mask = 0x5Au)
    {
        std::vector<uint8_t> bytes;
        if (!ReadRawBytes(path, bytes) || offset >= bytes.size()) {
            return false;
        }
        bytes[offset] ^= mask;
        return WriteRawBytes(path, bytes);
    }

    inline bool FindFirstDiffOffset(std::span<const uint8_t> a, std::span<const uint8_t> b, size_t &outOffset)
    {
        const size_t minLen = std::min(a.size(), b.size());
        for (size_t i = 0; i < minLen; ++i) {
            if (a[i] != b[i]) {
                outOffset = i;
                return true;
            }
        }
        return false;
    }

} // namespace sky_test
