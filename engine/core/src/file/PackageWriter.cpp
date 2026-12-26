//
// Deterministic C++ SKYPGK2 volume writer and unified package.meta generator.
//

#include <core/file/PackageWriter.h>

#include <core/crypto/crc32/Crc32.h>
#include <core/file/BinaryCodec.h>
#include <core/file/FileSystem.h>
#include <core/file/FileTransaction.h>
#include <core/logger/Logger.h>
#include <core/util/Uuid.h>

#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <unordered_set>

static const char *TAG = "PackageWriter";

namespace sky {

    namespace {

        constexpr size_t STREAM_CHUNK_BYTES = 1024u * 1024u;

        uint64_t AlignUp(uint64_t value, uint64_t alignment)
        {
            const uint64_t rem = value % alignment;
            return rem == 0 ? value : (value + (alignment - rem));
        }

        struct PreparedEntry {
            std::string           logicalPath;
            std::filesystem::path sourcePath;
            const uint8_t        *memoryData = nullptr;
            uint64_t              size       = 0;
            bool                  useMemory  = false;
        };

        std::string FormatVolumeFileName(const std::string &groupName, uint32_t volumeIndex)
        {
            char suffix[16] = {};
            std::snprintf(suffix, sizeof(suffix), "%03u.pkg", volumeIndex);
            return groupName + suffix;
        }

        bool WriteAllBytes(std::ofstream &stream, const uint8_t *data, size_t size)
        {
            if (size == 0) {
                return true;
            }
            stream.write(reinterpret_cast<const char *>(data), static_cast<std::streamsize>(size));
            return static_cast<bool>(stream);
        }

        bool WritePaddingZeros(std::ofstream &stream, size_t count)
        {
            if (count == 0) {
                return true;
            }
            static constexpr uint8_t ZEROS[64] = {};
            while (count > 0) {
                const size_t step = std::min(count, sizeof(ZEROS));
                if (!WriteAllBytes(stream, ZEROS, step)) {
                    return false;
                }
                count -= step;
            }
            return true;
        }

        bool WriteSingleVolume(const std::filesystem::path        &finalPath,
                               const std::filesystem::path        &tempPath,
                               uint64_t                            groupPackageId,
                               uint32_t                            volumeIndex,
                               uint32_t                            volumeCount,
                               const std::vector<PreparedEntry>   &entries,
                               uint64_t                           &outVolumeSize,
                               std::string                        &outError)
        {
            std::ofstream out(ToNativeFsPath(tempPath), std::ios::binary | std::ios::trunc);
            if (!out) {
                outError = "failed to open temporary pkg volume for writing: " + tempPath.string();
                return false;
            }

            if (!WritePaddingZeros(out, PKG_HEADER_SIZE)) {
                outError = "failed to reserve pkg header: " + finalPath.string();
                return false;
            }

            uint64_t             cursor = PKG_HEADER_SIZE;
            std::vector<uint8_t> toc;
            std::vector<uint8_t> ioBuf(STREAM_CHUNK_BYTES);

            for (const auto &entry : entries) {
                const uint64_t alignedOffset = AlignUp(cursor, PKG_ALIGNMENT);
                const uint64_t padBytes      = alignedOffset - cursor;
                if (!WritePaddingZeros(out, static_cast<size_t>(padBytes))) {
                    outError = "failed to write entry alignment padding: " + entry.logicalPath;
                    return false;
                }
                cursor = alignedOffset;

                uint32_t crc = 0;
                if (entry.useMemory) {
                    if (entry.size > 0) {
                        if (!WriteAllBytes(out, entry.memoryData, static_cast<size_t>(entry.size))) {
                            outError = "failed to write memory payload: " + entry.logicalPath;
                            return false;
                        }
                        crc = CalcCrc32(entry.memoryData, static_cast<size_t>(entry.size));
                    }
                    cursor += entry.size;
                } else {
                    std::ifstream in(ToNativeFsPath(entry.sourcePath), std::ios::binary);
                    if (!in) {
                        outError = "failed to open source file: " + entry.sourcePath.string();
                        return false;
                    }
                    uint64_t remaining = entry.size;
                    while (remaining > 0) {
                        const size_t toRead = static_cast<size_t>(std::min<uint64_t>(remaining, ioBuf.size()));
                        in.read(reinterpret_cast<char *>(ioBuf.data()), static_cast<std::streamsize>(toRead));
                        const std::streamsize got = in.gcount();
                        if (got != static_cast<std::streamsize>(toRead)) {
                            outError = "short read while packing file: " + entry.sourcePath.string();
                            return false;
                        }
                        if (!WriteAllBytes(out, ioBuf.data(), toRead)) {
                            outError = "failed to write file payload: " + entry.logicalPath;
                            return false;
                        }
                        crc = CalcCrc32(ioBuf.data(), toRead, crc);
                        remaining -= toRead;
                    }
                    // Ensure source file did not grow after pre-scan.
                    char extraByte = 0;
                    if (in.read(&extraByte, 1) && in.gcount() > 0) {
                        outError = "source file changed size during packing: " + entry.sourcePath.string();
                        return false;
                    }
                    cursor += entry.size;
                }

                AppendU16LE(toc, static_cast<uint16_t>(entry.logicalPath.size()));
                toc.insert(toc.end(), entry.logicalPath.begin(), entry.logicalPath.end());
                AppendU64LE(toc, alignedOffset);
                AppendU64LE(toc, entry.size);
                AppendU64LE(toc, entry.size);
                toc.push_back(0u);
                AppendU32LE(toc, crc);
                AppendU32LE(toc, PKG_ALIGNMENT);
            }

            if (toc.size() > PKG_MAX_TOC_BYTES) {
                outError = "pkg TOC exceeds 256 MiB limit: " + finalPath.string();
                return false;
            }
            const uint64_t tocOffset = cursor;
            const uint32_t tocSize   = static_cast<uint32_t>(toc.size());
            const uint32_t tocCrc    = CalcCrc32(toc.data(), toc.size());

            if (!WriteAllBytes(out, toc.data(), toc.size())) {
                outError = "failed to write pkg TOC: " + finalPath.string();
                return false;
            }
            const uint64_t totalSize = tocOffset + tocSize;

            std::vector<uint8_t> header;
            header.reserve(PKG_HEADER_SIZE);
            header.insert(header.end(), PKG_MAGIC, PKG_MAGIC + sizeof(PKG_MAGIC));
            AppendU32LE(header, PKG_FORMAT_VERSION);
            AppendU64LE(header, groupPackageId);
            AppendU32LE(header, volumeIndex);
            AppendU32LE(header, volumeCount);
            AppendU32LE(header, static_cast<uint32_t>(entries.size()));
            AppendU64LE(header, tocOffset);
            AppendU32LE(header, tocSize);
            AppendU32LE(header, tocCrc);

            out.seekp(0, std::ios::beg);
            if (!out || !WriteAllBytes(out, header.data(), header.size())) {
                outError = "failed to finalize pkg header: " + finalPath.string();
                return false;
            }
            out.flush();
            if (!out) {
                outError = "failed to flush pkg volume: " + finalPath.string();
                return false;
            }
            out.close();

            outVolumeSize = totalSize;
            return true;
        }

        void CleanupFiles(const std::vector<std::filesystem::path> &paths)
        {
            std::error_code ec;
            for (const auto &path : paths) {
                if (!path.empty()) {
                    std::filesystem::remove(ToNativeFsPath(path), ec);
                }
            }
        }

        std::string MakeTempToken()
        {
            static constexpr char HEX[] = "0123456789abcdef";
            const Uuid            id    = Uuid::Create();
            std::string           token;
            token.reserve(12u);
            for (size_t i = 0; i < 6u; ++i) {
                token.push_back(HEX[(id.data[i] >> 4u) & 0x0Fu]);
                token.push_back(HEX[id.data[i] & 0x0Fu]);
            }
            return token;
        }

        std::string JoinErrors(const std::vector<std::string> &errors)
        {
            std::string combined;
            for (size_t i = 0; i < errors.size(); ++i) {
                if (i > 0) {
                    combined += "; ";
                }
                combined += errors[i];
            }
            return combined;
        }

        bool IsStaleTempOrBackupName(const std::string &fileName)
        {
            if (!fileName.ends_with(".tmp") && !fileName.ends_with(".bak")) {
                return false;
            }
            return fileName.starts_with("package.meta.") || fileName.ends_with(".pkg.tmp") || fileName.ends_with(".pkg.bak") ||
                   fileName.find(".pkg.") != std::string::npos;
        }

        struct PreparedGroup {
            std::string                name;
            uint64_t                   packageId = 0;
            std::vector<PreparedEntry> entries;
        };

        struct PlannedVolume {
            std::string                fileName;
            std::filesystem::path      finalPath;
            std::filesystem::path      tempPath;
            std::vector<PreparedEntry> entries;
        };

        struct PlannedGroup {
            std::string                name;
            uint64_t                   packageId = 0;
            std::vector<PlannedVolume> volumes;
        };

        bool RemoveStalePackageFiles(const std::filesystem::path           &outputDir,
                                     const std::unordered_set<std::string> *skipFileNames,
                                     bool                                   includeTemps,
                                     std::string                           *outError)
        {
            const auto      nativeOutDir = ToNativeFsPath(outputDir);
            std::error_code ec;
            const auto      dirStatus = std::filesystem::symlink_status(nativeOutDir, ec);
            if (ec == std::errc::no_such_file_or_directory || (!ec && !std::filesystem::exists(dirStatus))) {
                return true;
            }
            if (ec) {
                if (outError != nullptr) {
                    *outError = ec.message();
                }
                return false;
            }
            std::filesystem::directory_iterator       it(nativeOutDir, ec);
            const std::filesystem::directory_iterator end;
            if (ec) {
                if (outError != nullptr) {
                    *outError = ec.message();
                }
                return false;
            }

            std::vector<std::string> errors;
            while (it != end) {
                const auto entryPath = it->path();
                const auto fileName  = entryPath.filename().string();
                if (skipFileNames == nullptr || !skipFileNames->contains(fileName)) {
                    const bool isMeta     = fileName == PKG_META_FILENAME || fileName == "resource.meta" || fileName == "shader.meta";
                    const bool isPkg      = entryPath.extension() == ".pkg";
                    const bool isTmpOrBak = includeTemps && IsStaleTempOrBackupName(fileName);
                    if (isMeta || isPkg || isTmpOrBak) {
                        ec.clear();
                        const auto nativeEntry = ToNativeFsPath(entryPath);
                        const auto st          = std::filesystem::symlink_status(nativeEntry, ec);
                        if (ec) {
                            errors.push_back("failed to inspect stale package entry '" + entryPath.string() + "': " + ec.message());
                        } else if (std::filesystem::is_regular_file(st) || std::filesystem::is_symlink(st)) {
                            ec.clear();
                            std::filesystem::remove(nativeEntry, ec);
                            if (ec) {
                                errors.push_back("failed to remove stale package file '" + entryPath.string() + "': " + ec.message());
                            }
                        } else {
                            errors.push_back("refusing to remove non-regular stale package entry '" + entryPath.string() + "'");
                        }
                    }
                }
                ec.clear();
                it.increment(ec);
                if (ec) {
                    errors.push_back("failed advancing directory scan under '" + outputDir.string() + "': " + ec.message());
                    break;
                }
            }

            if (!errors.empty()) {
                if (outError != nullptr) {
                    *outError = JoinErrors(errors);
                }
                return false;
            }
            return true;
        }

        bool PrepareGroups(const PackageWriteOptions &options, std::vector<PreparedGroup> &outGroups, std::string &outError)
        {
            std::unordered_set<std::string> seenGroupNames;
            std::unordered_set<std::string> seenLowerPaths;
            uint64_t                        totalEntries = 0;

            for (const auto &group : options.groups) {
                if (!IsValidPackageGroupName(group.name)) {
                    outError = "invalid package group name: " + group.name;
                    return false;
                }
                if (!seenGroupNames.insert(group.name).second) {
                    outError = "duplicate package group name: " + group.name;
                    return false;
                }
                if (group.entries.empty()) {
                    continue;
                }

                PreparedGroup pg;
                pg.name      = group.name;
                pg.packageId = ComputePackageGroupId(options.packageId, group.name);
                pg.entries.reserve(group.entries.size());

                for (const auto &entry : group.entries) {
                    if (!IsCanonicalPackageTocPath(entry.logicalPath)) {
                        outError = "non-canonical package entry path: " + entry.logicalPath;
                        return false;
                    }
                    if (entry.logicalPath.size() > std::numeric_limits<uint16_t>::max()) {
                        outError = "package entry path exceeds 65535 bytes: " + entry.logicalPath;
                        return false;
                    }
                    if (!seenLowerPaths.insert(FoldPackagePathAsciiLower(entry.logicalPath)).second) {
                        outError = "duplicate or case-colliding package entry path: " + entry.logicalPath;
                        return false;
                    }

                    PreparedEntry pe;
                    pe.logicalPath = entry.logicalPath;
                    pe.useMemory   = entry.useMemory;
                    if (entry.useMemory) {
                        pe.memoryData = entry.memoryBytes.data();
                        pe.size       = entry.memoryBytes.size();
                    } else {
                        std::error_code ec;
                        const auto      nativeSource = ToNativeFsPath(entry.sourcePath);
                        const auto      st           = std::filesystem::symlink_status(nativeSource, ec);
                        if (ec) {
                            outError = "cannot inspect package source '" + entry.sourcePath.string() + "': " + ec.message();
                            return false;
                        }
                        if (std::filesystem::is_symlink(st)) {
                            outError = "runtime file must not be a symlink: " + entry.sourcePath.string();
                            return false;
                        }
                        if (!std::filesystem::is_regular_file(st)) {
                            outError = "package source must be a regular file: " + entry.sourcePath.string();
                            return false;
                        }
                        ec.clear();
                        const uint64_t fileSize = std::filesystem::file_size(nativeSource, ec);
                        if (ec) {
                            outError = "cannot read file size '" + entry.sourcePath.string() + "': " + ec.message();
                            return false;
                        }
                        pe.sourcePath = entry.sourcePath;
                        pe.size       = fileSize;
                    }

                    pg.entries.push_back(std::move(pe));
                    if (++totalEntries > PKG_MAX_ENTRIES) {
                        outError = "package exceeds maximum entry count limit";
                        return false;
                    }
                }

                std::sort(pg.entries.begin(), pg.entries.end(),
                          [](const PreparedEntry &a, const PreparedEntry &b) { return a.logicalPath < b.logicalPath; });
                outGroups.push_back(std::move(pg));
            }

            if (outGroups.empty()) {
                outError = "no runtime files found to pack";
                return false;
            }
            return true;
        }

        bool PlanVolumes(const PackageWriteOptions   &options,
                         const std::string           &token,
                         std::vector<PreparedGroup>  &preparedGroups,
                         std::vector<PlannedGroup>   &outPlanned,
                         std::string                 &outError)
        {
            outPlanned.reserve(preparedGroups.size());
            for (auto &pg : preparedGroups) {
                PlannedGroup planned;
                planned.name      = pg.name;
                planned.packageId = pg.packageId;

                std::vector<std::vector<PreparedEntry>> buckets;
                if (options.volumeLimitBytes == 0) {
                    buckets.push_back(std::move(pg.entries));
                } else {
                    std::vector<PreparedEntry> current;
                    uint64_t                   currentTotal = PKG_HEADER_SIZE;
                    for (auto &entry : pg.entries) {
                        const uint64_t entryCost = AlignUp(entry.size, PKG_ALIGNMENT) + 2u + entry.logicalPath.size() + PKG_TOC_RECORD_SIZE;
                        if (!current.empty() && currentTotal + entryCost > options.volumeLimitBytes) {
                            buckets.push_back(std::move(current));
                            current.clear();
                            currentTotal = PKG_HEADER_SIZE;
                        }
                        if (current.empty() && PKG_HEADER_SIZE + entryCost > options.volumeLimitBytes) {
                            LOG_W(TAG, "'%s' (%llu bytes) exceeds volume limit (%llu bytes); placing in solo volume",
                                  entry.logicalPath.c_str(), static_cast<unsigned long long>(entry.size),
                                  static_cast<unsigned long long>(options.volumeLimitBytes));
                        }
                        currentTotal += entryCost;
                        current.push_back(std::move(entry));
                    }
                    if (!current.empty()) {
                        buckets.push_back(std::move(current));
                    }
                }

                if (buckets.size() > PKG_MAX_VOLUMES) {
                    outError = "group '" + planned.name + "' requires " + std::to_string(buckets.size()) + " volumes which exceeds the " +
                               std::to_string(PKG_MAX_VOLUMES) + " limit";
                    return false;
                }

                planned.volumes.reserve(buckets.size());
                for (size_t i = 0; i < buckets.size(); ++i) {
                    PlannedVolume pv;
                    pv.fileName  = FormatVolumeFileName(planned.name, static_cast<uint32_t>(i + 1u));
                    pv.finalPath = options.outputDir / pv.fileName;
                    pv.tempPath  = options.outputDir / (pv.fileName + "." + token + ".tmp");
                    pv.entries   = std::move(buckets[i]);
                    planned.volumes.push_back(std::move(pv));
                }
                outPlanned.push_back(std::move(planned));
            }
            return true;
        }

        bool WritePackageMetaTemp(const std::filesystem::path                 &metaTemp,
                                  const std::string                           &packageId,
                                  const std::vector<PackageWriteGroupResult>  &groupResults,
                                  std::string                                 &outError)
        {
            rapidjson::StringBuffer                    sb;
            rapidjson::Writer<rapidjson::StringBuffer> writer(sb);
            writer.StartObject();
            writer.Key("formatVersion");
            writer.Uint(PKG_FORMAT_VERSION);
            writer.Key("packageId");
            writer.String(packageId.c_str(), static_cast<rapidjson::SizeType>(packageId.size()));
            writer.Key("groups");
            writer.StartArray();
            for (const auto &gr : groupResults) {
                writer.StartObject();
                writer.Key("name");
                writer.String(gr.name.c_str(), static_cast<rapidjson::SizeType>(gr.name.size()));
                writer.Key("packageId");
                const std::string hexId = FormatPackageIdHex(gr.packageId);
                writer.String(hexId.c_str(), static_cast<rapidjson::SizeType>(hexId.size()));
                writer.Key("volumeCount");
                writer.Uint(static_cast<uint32_t>(gr.volumes.size()));
                writer.Key("volumes");
                writer.StartArray();
                for (const auto &vol : gr.volumes) {
                    writer.StartObject();
                    writer.Key("file");
                    writer.String(vol.file.c_str(), static_cast<rapidjson::SizeType>(vol.file.size()));
                    writer.Key("size");
                    writer.Uint64(vol.size);
                    writer.Key("entries");
                    writer.Uint(vol.entries);
                    writer.EndObject();
                }
                writer.EndArray();
                writer.EndObject();
            }
            writer.EndArray();
            writer.EndObject();

            std::ofstream metaOut(ToNativeFsPath(metaTemp), std::ios::binary | std::ios::trunc);
            if (!metaOut) {
                outError = "failed to write package.meta.tmp";
                return false;
            }
            metaOut.write(sb.GetString(), static_cast<std::streamsize>(sb.GetSize()));
            metaOut.put('\n');
            metaOut.flush();
            if (!metaOut) {
                outError = "failed to flush package.meta.tmp";
                return false;
            }
            return true;
        }

        bool CommitVolumesAndMeta(const std::filesystem::path              &outputDir,
                                  const std::string                        &token,
                                  const std::vector<PlannedGroup>          &plannedGroups,
                                  const std::filesystem::path              &metaTemp,
                                  const std::filesystem::path              &metaFinal,
                                  const std::vector<std::filesystem::path> &tempFiles,
                                  std::string                              &outError)
        {
            struct CommitTarget {
                std::string           fileName;
                std::filesystem::path finalPath;
                std::filesystem::path tempPath;
                std::filesystem::path backupPath;
                bool                  existedBefore = false;
                bool                  committed     = false;
            };

            std::vector<CommitTarget> targets;
            for (const auto &planned : plannedGroups) {
                for (const auto &pv : planned.volumes) {
                    targets.push_back({pv.fileName, pv.finalPath, pv.tempPath, {}, false, false});
                }
            }
            // package.meta commits strictly last after every volume is durable and in place.
            targets.push_back({PKG_META_FILENAME, metaFinal, metaTemp, {}, false, false});

            NativeFileSystem outFs(FilePath(outputDir), false);

            // Step 1: flush every staged temp before touching any live file.
            for (const auto &target : targets) {
                if (const auto fl = outFs.FlushFile(FilePath(target.tempPath.filename())); !fl) {
                    CleanupFiles(tempFiles);
                    outError = "failed to flush staged file '" + target.tempPath.string() + "': " + fl.message;
                    return false;
                }
            }

            // Step 2: validate target types and back up overwritten regular files.
            std::vector<std::filesystem::path> createdBackups;
            for (auto &target : targets) {
                std::error_code ec;
                const auto      nativeFinal = ToNativeFsPath(target.finalPath);
                const auto      st          = std::filesystem::symlink_status(nativeFinal, ec);
                if (ec == std::errc::no_such_file_or_directory || (!ec && !std::filesystem::exists(st))) {
                    continue;
                }
                if (ec) {
                    CleanupFiles(createdBackups);
                    CleanupFiles(tempFiles);
                    outError = "failed to inspect package target '" + target.finalPath.string() + "': " + ec.message();
                    return false;
                }
                if (!std::filesystem::is_regular_file(st)) {
                    CleanupFiles(createdBackups);
                    CleanupFiles(tempFiles);
                    outError = "cannot overwrite non-regular package target '" + target.finalPath.string() + "'";
                    return false;
                }

                target.existedBefore = true;
                target.backupPath    = outputDir / (target.fileName + "." + token + ".bak");
                ec.clear();
                std::filesystem::create_hard_link(nativeFinal, ToNativeFsPath(target.backupPath), ec);
                if (ec) {
                    const auto copySt = CopyFileExclusive(target.finalPath, target.backupPath);
                    if (!copySt) {
                        CleanupFiles(createdBackups);
                        CleanupFiles(tempFiles);
                        outError = "failed to back up package target '" + target.finalPath.string() + "': " + copySt.message;
                        return false;
                    }
                }
                createdBackups.push_back(target.backupPath);
            }

            // Step 3: atomic switch with reverse-order rollback on any error.
            for (size_t i = 0; i < targets.size(); ++i) {
                const auto st = outFs.ReplaceFileAtomic(FilePath(targets[i].tempPath.filename()), FilePath(targets[i].finalPath.filename()));
                if (st) {
                    targets[i].committed = true;
                    continue;
                }

                std::vector<std::string> errors;
                errors.push_back("failed to commit '" + targets[i].finalPath.string() + "': " + st.message);

                for (size_t k = i; k > 0; --k) {
                    auto &prev = targets[k - 1u];
                    if (!prev.committed) {
                        continue;
                    }
                    if (prev.existedBefore) {
                        const auto restoreSt =
                            outFs.ReplaceFileAtomic(FilePath(prev.backupPath.filename()), FilePath(prev.finalPath.filename()));
                        if (!restoreSt) {
                            errors.push_back("failed to restore backup '" + prev.finalPath.string() + "': " + restoreSt.message);
                        } else {
                            prev.backupPath.clear();
                        }
                    } else {
                        const auto removeSt = outFs.RemoveFile(FilePath(prev.finalPath.filename()));
                        if (!removeSt) {
                            errors.push_back("failed to remove uncommitted target '" + prev.finalPath.string() + "': " + removeSt.message);
                        }
                    }
                }

                for (size_t m = i; m < targets.size(); ++m) {
                    std::error_code rmEc;
                    std::filesystem::remove(ToNativeFsPath(targets[m].tempPath), rmEc);
                    if (rmEc) {
                        errors.push_back("failed to remove staged temp '" + targets[m].tempPath.string() + "': " + rmEc.message());
                    }
                    if (targets[m].existedBefore && !targets[m].backupPath.empty()) {
                        rmEc.clear();
                        std::filesystem::remove(ToNativeFsPath(targets[m].backupPath), rmEc);
                        if (rmEc) {
                            errors.push_back("failed to remove unused backup '" + targets[m].backupPath.string() + "': " + rmEc.message());
                        }
                    }
                }

                outError = JoinErrors(errors);
                return false;
            }

            // Step 4: remove backups and Step 5: post-commit fail-closed stale sweep.
            std::vector<std::string>        cleanupErrors;
            std::unordered_set<std::string> keepFileNames;
            for (const auto &target : targets) {
                keepFileNames.insert(target.fileName);
                if (target.existedBefore && !target.backupPath.empty()) {
                    std::error_code rmEc;
                    std::filesystem::remove(ToNativeFsPath(target.backupPath), rmEc);
                    if (rmEc) {
                        cleanupErrors.push_back("failed to remove backup '" + target.backupPath.string() + "': " + rmEc.message());
                        keepFileNames.insert(target.backupPath.filename().string());
                    }
                }
            }

            std::string staleErr;
            if (!RemoveStalePackageFiles(outputDir, &keepFileNames, true, &staleErr)) {
                cleanupErrors.push_back(std::move(staleErr));
            }
            if (!cleanupErrors.empty()) {
                outError = JoinErrors(cleanupErrors);
                return false;
            }
            return true;
        }

    } // namespace

    bool CollectDirectoryPackageEntries(const std::filesystem::path    &rootDir,
                                        const std::vector<std::string> &subDirs,
                                        std::vector<PackageWriteEntry> &outEntries,
                                        std::string                    &outError)
    {
        outEntries.clear();
        outError.clear();

        const auto      nativeRootDir = ToNativeFsPath(rootDir);
        std::error_code ec;
        const auto      rootStatus = std::filesystem::symlink_status(nativeRootDir, ec);
        if (ec || !std::filesystem::is_directory(rootStatus)) {
            outError = "package root directory does not exist: " + rootDir.string();
            return false;
        }

        for (const auto &subName : subDirs) {
            std::string canonicalSub;
            if (!NormalizeLogicalPath(subName, canonicalSub)) {
                outError = "invalid package subdirectory: " + subName;
                return false;
            }
            const std::filesystem::path subPath       = rootDir / canonicalSub;
            const auto                  nativeSubPath = ToNativeFsPath(subPath);
            ec.clear();
            const auto subStatus = std::filesystem::symlink_status(nativeSubPath, ec);
            if (ec == std::errc::no_such_file_or_directory) {
                continue;
            }
            if (ec) {
                outError = "failed to inspect package directory '" + subPath.string() + "': " + ec.message();
                return false;
            }
            if (std::filesystem::is_symlink(subStatus)) {
                outError = "package directory must not be a symlink: " + subPath.string();
                return false;
            }
            if (!std::filesystem::is_directory(subStatus)) {
                outError = "expected directory in package root: " + subPath.string();
                return false;
            }

            std::filesystem::recursive_directory_iterator       it(nativeSubPath, ec);
            const std::filesystem::recursive_directory_iterator end;
            if (ec) {
                outError = "failed to scan package directory '" + subPath.string() + "': " + ec.message();
                return false;
            }
            while (it != end) {
                const auto entryPath = it->path();
                ec.clear();
                const auto st = std::filesystem::symlink_status(ToNativeFsPath(entryPath), ec);
                if (ec) {
                    outError = "failed to inspect entry '" + entryPath.string() + "': " + ec.message();
                    return false;
                }
                if (std::filesystem::is_symlink(st)) {
                    outError = "runtime file must not be a symlink: " + entryPath.string();
                    return false;
                }
                if (std::filesystem::is_regular_file(st)) {
                    const auto  relPath = entryPath.lexically_relative(nativeRootDir);
                    std::string canonicalRel;
                    if (!NormalizeLogicalPath(relPath.generic_string(), canonicalRel) || !IsCanonicalPackageTocPath(canonicalRel)) {
                        outError = "non-canonical package entry path: " + relPath.generic_string();
                        return false;
                    }
                    PackageWriteEntry entry;
                    entry.logicalPath = std::move(canonicalRel);
                    entry.sourcePath  = entryPath;
                    entry.useMemory   = false;
                    outEntries.push_back(std::move(entry));
                } else if (!std::filesystem::is_directory(st)) {
                    outError = "unsupported non-regular file in package tree: " + entryPath.string();
                    return false;
                }
                it.increment(ec);
                if (ec) {
                    outError = "failed advancing directory scan under '" + subPath.string() + "': " + ec.message();
                    return false;
                }
            }
        }

        std::sort(outEntries.begin(), outEntries.end(),
                  [](const PackageWriteEntry &a, const PackageWriteEntry &b) { return a.logicalPath < b.logicalPath; });
        return true;
    }

    bool RemoveStalePackages(const std::filesystem::path &outputDir, std::string *outError)
    {
        return RemoveStalePackageFiles(outputDir, nullptr, true, outError);
    }

    PackageWriteResult WritePackage(const PackageWriteOptions &options)
    {
        PackageWriteResult result;
        if (options.outputDir.empty()) {
            result.error = "package output directory is required";
            return result;
        }
        if (options.packageId.empty()) {
            result.error = "packageId is required";
            return result;
        }
        if (options.groups.empty()) {
            result.error = "at least one package group is required";
            return result;
        }

        std::error_code ec;
        std::filesystem::create_directories(ToNativeFsPath(options.outputDir), ec);
        if (ec) {
            result.error = "failed to create package output directory: " + ec.message();
            return result;
        }

        std::vector<PreparedGroup> preparedGroups;
        if (!PrepareGroups(options, preparedGroups, result.error)) {
            return result;
        }

        const std::string         token = MakeTempToken();
        std::vector<PlannedGroup> plannedGroups;
        if (!PlanVolumes(options, token, preparedGroups, plannedGroups, result.error)) {
            return result;
        }

        std::vector<std::filesystem::path>   tempFiles;
        std::vector<PackageWriteGroupResult> groupResults;
        groupResults.reserve(plannedGroups.size());
        for (const auto &planned : plannedGroups) {
            PackageWriteGroupResult gr;
            gr.name      = planned.name;
            gr.packageId = planned.packageId;
            gr.volumes.reserve(planned.volumes.size());
            const uint32_t volCount = static_cast<uint32_t>(planned.volumes.size());
            for (size_t i = 0; i < planned.volumes.size(); ++i) {
                const auto &pv = planned.volumes[i];
                tempFiles.push_back(pv.tempPath);
                uint64_t volSize = 0;
                if (!WriteSingleVolume(pv.finalPath, pv.tempPath, planned.packageId, static_cast<uint32_t>(i + 1u), volCount, pv.entries, volSize,
                                       result.error)) {
                    CleanupFiles(tempFiles);
                    return result;
                }
                gr.volumes.push_back({pv.fileName, volSize, static_cast<uint32_t>(pv.entries.size())});
            }
            groupResults.push_back(std::move(gr));
        }

        const std::filesystem::path metaFinal = options.outputDir / PKG_META_FILENAME;
        const std::filesystem::path metaTemp  = options.outputDir / (std::string(PKG_META_FILENAME) + "." + token + ".tmp");
        tempFiles.push_back(metaTemp);
        if (!WritePackageMetaTemp(metaTemp, options.packageId, groupResults, result.error)) {
            CleanupFiles(tempFiles);
            return result;
        }

        if (!CommitVolumesAndMeta(options.outputDir, token, plannedGroups, metaTemp, metaFinal, tempFiles, result.error)) {
            return result;
        }

        result.ok           = true;
        result.manifestPath = metaFinal;
        result.groups       = std::move(groupResults);
        return result;
    }

} // namespace sky
