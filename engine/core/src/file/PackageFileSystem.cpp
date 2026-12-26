//
// Read-only .pkg filesystem supporting single and multi-volume containers.
//

#include <core/file/FileSystem.h>

#include <core/archive/MemoryStreamArchive.h>
#include <core/crypto/crc32/Crc32.h>
#include <core/file/BinaryCodec.h>
#include <core/file/PackageFormat.h>
#include <core/logger/Logger.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

static const char *TAG = "PackageFileSystem";

namespace sky {

    struct PackageFileSystem::Entry {
        uint32_t volumeSlot = 0;
        uint64_t offset     = 0;
        uint64_t size       = 0;
        uint32_t crc        = 0;
    };

    struct PackageFileSystem::VolumeData {
        FileSystemPtr                          source;
        std::string                            identity;
        std::vector<FilePtr>                   volumes;
        std::unordered_map<std::string, Entry> entries;
        uint64_t                               packageId   = 0;
        uint32_t                               volumeIndex = 0;
        uint32_t                               volumeCount = 0;
        uint64_t                               volumeSize  = 0;
        bool                                   valid       = false;
    };

    namespace {

        bool ReadStringBytes(ByteSpanReader &reader, size_t count, std::string &out)
        {
            std::span<const uint8_t> bytes;
            if (!reader.ReadSpan(count, bytes)) {
                return false;
            }
            out.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
            return true;
        }

        struct VolumeHeader {
            uint64_t packageId   = 0;
            uint32_t volumeIndex = 0;
            uint32_t volumeCount = 0;
            uint32_t entryCount  = 0;
            uint64_t tocOffset   = 0;
            uint32_t tocSize     = 0;
            uint32_t tocCrc      = 0;
        };

        bool ParseHeader(const uint8_t (&raw)[PKG_HEADER_SIZE], const std::string &volumePath, VolumeHeader &out)
        {
            ByteSpanReader reader(raw, PKG_HEADER_SIZE);
            char           magic[8] = {};
            uint32_t       version  = 0;
            if (!reader.ReadBytes(magic, sizeof(magic)) || std::memcmp(magic, PKG_MAGIC, sizeof(PKG_MAGIC)) != 0) {
                LOG_E(TAG, "invalid pkg magic: %s", volumePath.c_str());
                return false;
            }
            if (!reader.ReadU32LE(version) || version != PackageFileSystem::FORMAT_VERSION) {
                LOG_E(TAG, "unsupported pkg version: %s", volumePath.c_str());
                return false;
            }
            if (!reader.ReadU64LE(out.packageId) || !reader.ReadU32LE(out.volumeIndex) || !reader.ReadU32LE(out.volumeCount) ||
                !reader.ReadU32LE(out.entryCount) || !reader.ReadU64LE(out.tocOffset) || !reader.ReadU32LE(out.tocSize) ||
                !reader.ReadU32LE(out.tocCrc)) {
                LOG_E(TAG, "truncated pkg header: %s", volumePath.c_str());
                return false;
            }
            if (out.volumeIndex == 0 || out.volumeCount == 0 || out.volumeCount > PackageFileSystem::MAX_VOLUMES ||
                out.volumeIndex > out.volumeCount || out.entryCount > PKG_MAX_ENTRIES || out.tocOffset < PKG_HEADER_SIZE ||
                out.tocSize > PKG_MAX_TOC_BYTES || out.tocOffset > std::numeric_limits<uint64_t>::max() - out.tocSize ||
                (out.entryCount > 0 && out.tocSize < static_cast<uint64_t>(out.entryCount) * (2u + 1u + PKG_TOC_RECORD_SIZE)) ||
                (out.entryCount == 0 && out.tocSize != 0)) {
                LOG_E(TAG, "invalid pkg header: %s", volumePath.c_str());
                return false;
            }
            return true;
        }

        class PackageFile final : public IFile {
        public:
            PackageFile(FilePtr volume, uint64_t offset, uint64_t size, std::string path, uint32_t crc)
                : volume(std::move(volume)), offset(offset), size(size), crc(crc), path(std::move(path))
            {
            }

            bool GetSize(uint64_t &outSize) const override
            {
                outSize = size;
                return true;
            }

            FileReadResult ReadRange(uint64_t readOffset, uint64_t readSize, uint8_t *out) const override
            {
                if (readOffset > size || readSize > size - readOffset || offset > std::numeric_limits<uint64_t>::max() - readOffset) {
                    return {FileReadError::OutOfRange, 0};
                }
                if (readSize == 0) {
                    return {FileReadError::None, 0};
                }
                if (out == nullptr || readSize > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
                    return {FileReadError::IOError, 0};
                }
                const auto res = volume->ReadRange(offset + readOffset, readSize, out);
                if (res && res.bytesRead != readSize) {
                    return {FileReadError::ShortRead, res.bytesRead};
                }
                return res;
            }

            void ReadData(uint64_t readOffset, uint64_t readSize, uint8_t *out) override
            {
                if (out == nullptr || readSize == 0 || readSize > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
                    return;
                }
                if (readOffset >= size || offset > std::numeric_limits<uint64_t>::max() - readOffset) {
                    std::memset(out, 0, static_cast<size_t>(readSize));
                    return;
                }
                const uint64_t count = std::min(readSize, size - readOffset);
                const auto     res   = volume->ReadRange(offset + readOffset, count, out);
                if (!res || res.bytesRead != count) {
                    std::memset(out, 0, static_cast<size_t>(readSize));
                    return;
                }
                if (count < readSize) {
                    std::memset(out + count, 0, static_cast<size_t>(readSize - count));
                }
            }

            IStreamArchivePtr ReadAsArchive() override
            {
                const BinaryDataPtr data = ReadBin();
                return data != nullptr ? IStreamArchivePtr(new IMemoryArchive(data)) : IStreamArchivePtr{};
            }

            OStreamArchivePtr WriteAsArchive() override
            {
                return {};
            }

            bool ReadBin(std::vector<uint8_t> &out) override
            {
                if (size > out.max_size()) {
                    out.clear();
                    return false;
                }
                std::vector<uint8_t> data(static_cast<size_t>(size));
                if (!ReadAllVerified(data.data(), data.size())) {
                    out.clear();
                    return false;
                }
                out = std::move(data);
                return true;
            }

            bool ReadString(std::string &out) override
            {
                if (size > out.max_size()) {
                    out.clear();
                    return false;
                }
                std::string data(static_cast<size_t>(size), '\0');
                if (!ReadAllVerified(reinterpret_cast<uint8_t *>(data.data()), data.size())) {
                    out.clear();
                    return false;
                }
                out = std::move(data);
                return true;
            }

            BinaryDataPtr ReadBin() override
            {
                if (size > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())) {
                    return nullptr;
                }
                const BinaryDataPtr data = new BinaryData(static_cast<uint32_t>(size));
                return ReadAllVerified(data->Data(), data->Size()) ? data : BinaryDataPtr{};
            }

            std::optional<uint64_t> AppendData(const char * /*data*/, uint64_t /*size*/) override
            {
                return std::nullopt;
            }

            std::string GetPath() const override
            {
                return path;
            }

        private:
            bool ReadAllVerified(uint8_t *dst, size_t len) const
            {
                if (len != 0) {
                    const auto res = volume->ReadRange(offset, len, dst);
                    if (!res || res.bytesRead != len) {
                        return false;
                    }
                }
                return CalcCrc32(dst, len) == crc;
            }

            FilePtr     volume;
            uint64_t    offset;
            uint64_t    size;
            uint32_t    crc;
            std::string path;
        };

    } // namespace

    PackageFileSystem::PackageFileSystem(const FileSystemPtr &source, std::string volumePath)
        : volume(LoadSingleVolume(source, volumePath))
    {
        BuildSelfPath();
    }

    PackageFileSystem::PackageFileSystem(std::shared_ptr<const VolumeData> volumeData, std::string prefix)
        : volume(std::move(volumeData)), prefix(std::move(prefix))
    {
        BuildSelfPath();
    }

    PackageFileSystem::~PackageFileSystem() = default;

    CounterPtr<PackageFileSystem> PackageFileSystem::Create(const FileSystemPtr &source, const std::vector<PackageGroupSpec> &groups)
    {
        auto data = LoadGroups(source, groups, true);
        if (data == nullptr || !data->valid) {
            return nullptr;
        }
        return new PackageFileSystem(std::move(data));
    }

    bool PackageFileSystem::ListFiles(std::vector<std::string> &out) const
    {
        out.clear();
        if (!IsValid()) {
            return false;
        }
        out.reserve(volume->entries.size());
        for (const auto &[entryPath, entry] : volume->entries) {
            (void)entry;
            if (prefix.empty()) {
                out.push_back(entryPath);
            } else if (entryPath.size() > prefix.size() + 1 && entryPath.compare(0, prefix.size(), prefix) == 0 &&
                       entryPath[prefix.size()] == '/') {
                out.push_back(entryPath.substr(prefix.size() + 1));
            }
        }
        std::sort(out.begin(), out.end());
        return true;
    }

    bool PackageFileSystem::IsValid() const
    {
        return volume != nullptr && volume->valid;
    }

    uint64_t PackageFileSystem::PackageId() const
    {
        return volume != nullptr ? volume->packageId : 0;
    }

    uint32_t PackageFileSystem::VolumeIndex() const
    {
        return volume != nullptr ? volume->volumeIndex : 0;
    }

    uint32_t PackageFileSystem::VolumeCount() const
    {
        return volume != nullptr ? volume->volumeCount : 0;
    }

    uint64_t PackageFileSystem::VolumeSize() const
    {
        return volume != nullptr ? volume->volumeSize : 0;
    }

    std::shared_ptr<PackageFileSystem::VolumeData> PackageFileSystem::LoadSingleVolume(const FileSystemPtr &source, const std::string &volumePath)
    {
        if (source == nullptr || volumePath.empty()) {
            return std::make_shared<VolumeData>();
        }
        PackageGroupSpec group;
        group.name = volumePath;
        group.volumes.push_back({volumePath, 0});
        return LoadGroups(source, {group}, false);
    }

    std::shared_ptr<PackageFileSystem::VolumeData> PackageFileSystem::LoadGroups(const FileSystemPtr &source,
                                                                                 const std::vector<PackageGroupSpec> &groups,
                                                                                 bool validateSequence)
    {
        auto data = std::make_shared<VolumeData>();
        if (source == nullptr || groups.empty()) {
            return data;
        }
        data->source = source;
        std::unordered_set<std::string> seenLowerPaths;

        for (const auto &group : groups) {
            if (group.volumes.empty() || group.volumes.size() > MAX_VOLUMES) {
                LOG_E(TAG, "invalid volume count in pkg group '%s'", group.name.c_str());
                return data;
            }
            if (!data->identity.empty()) {
                data->identity += ",";
            }
            data->identity += group.name;

            uint64_t       groupPackageId = 0;
            const uint32_t expectedCount  = static_cast<uint32_t>(group.volumes.size());
            for (size_t idx = 0; idx < group.volumes.size(); ++idx) {
                const auto &spec       = group.volumes[idx];
                const auto  volumeFile = source->OpenFile(FilePath(spec.path));
                if (volumeFile == nullptr) {
                    LOG_E(TAG, "cannot open pkg volume: %s", spec.path.c_str());
                    return data;
                }

                uint8_t    rawHeader[PKG_HEADER_SIZE] = {};
                const auto hdrRead                    = volumeFile->ReadRange(0, PKG_HEADER_SIZE, rawHeader);
                if (!hdrRead || hdrRead.bytesRead != PKG_HEADER_SIZE) {
                    LOG_E(TAG, "cannot read pkg header: %s", spec.path.c_str());
                    return data;
                }
                VolumeHeader header;
                if (!ParseHeader(rawHeader, spec.path, header)) {
                    return data;
                }
                const uint64_t volumeSize   = header.tocOffset + header.tocSize;
                uint64_t       physicalSize = 0;
                if (!volumeFile->GetSize(physicalSize) || physicalSize != volumeSize) {
                    LOG_E(TAG, "pkg physical size mismatch (%llu != %llu): %s", static_cast<unsigned long long>(physicalSize),
                          static_cast<unsigned long long>(volumeSize), spec.path.c_str());
                    return data;
                }
                if (idx == 0) {
                    groupPackageId = header.packageId;
                }
                if (validateSequence) {
                    if (header.packageId != groupPackageId ||
                        (group.checkPackageId && header.packageId != group.expectedPackageId) ||
                        header.volumeIndex != static_cast<uint32_t>(idx) + 1 ||
                        header.volumeCount != expectedCount ||
                        (spec.expectedSize != 0 && volumeSize != spec.expectedSize)) {
                        LOG_E(TAG, "inconsistent pkg volume: %s", spec.path.c_str());
                        return data;
                    }
                }

                std::vector<uint8_t> toc(header.tocSize, 0);
                if (header.tocSize != 0) {
                    const auto tocRead = volumeFile->ReadRange(header.tocOffset, header.tocSize, toc.data());
                    if (!tocRead || tocRead.bytesRead != header.tocSize) {
                        LOG_E(TAG, "corrupt or truncated pkg TOC: %s", spec.path.c_str());
                        return data;
                    }
                }
                if (CalcCrc32(toc.data(), toc.size()) != header.tocCrc) {
                    LOG_E(TAG, "corrupt or truncated pkg TOC: %s", spec.path.c_str());
                    return data;
                }

                const uint32_t slot = static_cast<uint32_t>(data->volumes.size());
                volumeFile->MarkImmutable(volumeSize);
                data->volumes.push_back(volumeFile);
                if (slot == 0) {
                    data->packageId   = header.packageId;
                    data->volumeIndex = header.volumeIndex;
                    data->volumeCount = header.volumeCount;
                    data->volumeSize  = volumeSize;
                }

                if (header.entryCount > PKG_MAX_ENTRIES - data->entries.size()) {
                    LOG_E(TAG, "pkg entry count limit exceeded: %s", spec.path.c_str());
                    return data;
                }
                data->entries.reserve(data->entries.size() + header.entryCount);
                ByteSpanReader reader(toc);
                for (uint32_t i = 0; i < header.entryCount; ++i) {
                    uint16_t    pathLength = 0;
                    std::string path;
                    Entry       entry;
                    entry.volumeSlot      = slot;
                    uint64_t uncompressed = 0;
                    uint8_t  compression  = 0;
                    uint32_t alignment    = 0;
                    if (!reader.ReadU16LE(pathLength) || pathLength == 0 || !ReadStringBytes(reader, pathLength, path) ||
                        !reader.ReadU64LE(entry.offset) || !reader.ReadU64LE(entry.size) || !reader.ReadU64LE(uncompressed) ||
                        !reader.ReadU8(compression) || !reader.ReadU32LE(entry.crc) || !reader.ReadU32LE(alignment)) {
                        LOG_E(TAG, "invalid pkg entry bounds in %s", spec.path.c_str());
                        return data;
                    }
                    if (compression != 0 || entry.size != uncompressed || alignment == 0 ||
                        entry.offset < PKG_HEADER_SIZE || entry.offset > header.tocOffset ||
                        entry.size > header.tocOffset - entry.offset || (entry.offset % alignment) != 0) {
                        LOG_E(TAG, "invalid pkg entry '%s' in %s", path.c_str(), spec.path.c_str());
                        return data;
                    }
                    if (!IsCanonicalPackageTocPath(path) ||
                        !seenLowerPaths.insert(FoldPackagePathAsciiLower(path)).second ||
                        !data->entries.emplace(std::move(path), entry).second) {
                        LOG_E(TAG, "duplicate, case-colliding, or non-canonical pkg entry in %s", spec.path.c_str());
                        return data;
                    }
                }
                if (reader.Remaining() != 0) {
                    LOG_E(TAG, "trailing bytes in pkg TOC: %s", spec.path.c_str());
                    return data;
                }
            }
        }

        data->valid = true;
        return data;
    }

    void PackageFileSystem::BuildSelfPath()
    {
        std::string path = "pkg|";
        path += volume != nullptr && volume->source != nullptr ? volume->source->GetPath().GetStr() : std::string();
        path += "|" + (volume != nullptr ? volume->identity : std::string()) + "|" + prefix;
        selfPath = FilePath(path);
    }

    bool PackageFileSystem::Resolve(const FilePath &path, std::string &out) const
    {
        std::string name;
        if (!NormalizePackageLookupPath(path.GetStr(), name)) {
            out.clear();
            return false;
        }
        if (prefix.empty()) {
            out = std::move(name);
            return !out.empty();
        }
        out = name.empty() ? prefix : (prefix + "/" + name);
        return true;
    }

    const PackageFileSystem::Entry *PackageFileSystem::Find(const std::string &name) const
    {
        if (volume == nullptr || !volume->valid || name.empty()) {
            return nullptr;
        }
        const auto iter = volume->entries.find(name);
        return iter == volume->entries.end() ? nullptr : &iter->second;
    }

    bool PackageFileSystem::FileExist(const FilePath &path) const
    {
        std::string name;
        return Resolve(path, name) && Find(name) != nullptr;
    }

    FilePtr PackageFileSystem::OpenFile(const FilePath &path)
    {
        std::string name;
        if (!Resolve(path, name)) {
            return nullptr;
        }
        const Entry *entry = Find(name);
        if (entry == nullptr) {
            return nullptr;
        }
        return FilePtr(new PackageFile(volume->volumes[entry->volumeSlot], entry->offset, entry->size, name, entry->crc));
    }

    FilePtr PackageFileSystem::CreateOrOpenFile(const FilePath & /*path*/)
    {
        return nullptr;
    }

    FileSystemPtr PackageFileSystem::CreateSubSystem(const std::string &path, bool createDir)
    {
        if (!IsValid() || createDir) {
            return nullptr;
        }
        std::string normalized;
        if (!NormalizePackageLookupPath(path, normalized)) {
            return nullptr;
        }
        std::string child = prefix;
        if (!normalized.empty()) {
            child = child.empty() ? std::move(normalized) : (child + "/" + normalized);
        }
        return FileSystemPtr(new PackageFileSystem(volume, std::move(child)));
    }

} // namespace sky
