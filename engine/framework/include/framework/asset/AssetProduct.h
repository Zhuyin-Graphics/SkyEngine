#pragma once

#include <core/file/FileSystem.h>
#include <core/util/Uuid.h>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sky {
    inline constexpr uint32_t ASSET_PRODUCT_MAGIC                  = 0x44525053;
    inline constexpr uint32_t ASSET_PRODUCT_VERSION                = 3;
    inline constexpr uint64_t ASSET_PRODUCT_HEADER_BYTES           = 64;
    inline constexpr uint32_t ASSET_PRODUCT_FLAG_HEADER_COMPRESSED = 1u << 0;
    inline constexpr uint8_t  ASSET_DEP_FLAG_SOFT                  = 1u << 0;

    enum class AssetLoadError : uint8_t {
        None = 0,
        InvalidUuid,
        MissingProduct,
        InactiveGeneratedProduct,
        CorruptProduct,
        MissingHandler,
        TypeMismatch,
        DecodeFailed,
        CookFailed,
        DependencyCycle,
        Cancelled,
        END
    };

    const char *AssetLoadErrorToString(AssetLoadError error) noexcept;

    enum class ProductError : uint32_t {
        None = 0,
        NotFound,
        InvalidData,
        Unsupported,
        IOError,
        Busy,
        OwnerConflict,
        Stale,
        END,
    };

    enum class AssetCommitState : uint32_t {
        NotCommitted = 0,
        Committed,
        CommittedNeedsRepair,
        RollbackFailed,
        END,
    };

    struct AssetProductInspection {
        std::string          type;
        std::vector<Uuid>    dependencies;
        std::vector<uint8_t> dependencyFlags;
        IStreamArchivePtr    payload;
        uint32_t             formatVersion = 0;
        uint32_t             flags         = 0;
        uint64_t             headerSize    = 0;
        uint64_t             checksum      = 0;
        uint64_t             bulkChecksum  = 0;
        uint64_t             bulkSize      = 0;
        uint64_t             bulkOffset    = 0;
        FilePtr              bulkFile;
    };

    struct AssetRecoveryIssue {
        std::string         stage;
        FilePath            path;
        FileOperationStatus status;
    };

    std::string
    DescribeAssetOperation(std::string_view message, AssetCommitState state, std::string_view stage, std::span<const AssetRecoveryIssue> recovery);

    struct ProductStatus {
        ProductError                    error = ProductError::None;
        std::string                     message;
        AssetCommitState                state = AssetCommitState::NotCommitted;
        std::string                     stage;
        std::vector<AssetRecoveryIssue> recovery;
        std::string                     Describe() const
        {
            return DescribeAssetOperation(message, state, stage, recovery);
        }
        explicit operator bool() const
        {
            return error == ProductError::None;
        }
    };

    struct AssetProductReference {
        Uuid        uuid;
        std::string type;
        bool        isSoft = false;
    };

    struct AssetFileWriteResult {
        FileOperationStatus             status;
        std::vector<AssetRecoveryIssue> recovery;
        explicit                        operator bool() const
        {
            return static_cast<bool>(status) && recovery.empty();
        }
    };

    // Atomic replacement never publishes a failed candidate; recovery identifies retained temporary files.
    AssetFileWriteResult SaveAtomic(const FileSystemPtr &fs, const FilePath &path, const std::string &text);

    struct CookBatchProductSink;

    class AssetPublicationScope {
    public:
        virtual ~AssetPublicationScope() = default;
    };

    class AssetPublicationGuard {
    public:
        virtual ~AssetPublicationGuard()                                                 = default;
        virtual ProductStatus Acquire(std::unique_ptr<AssetPublicationScope> &out) const = 0;
        // The source transaction already owns this directory lock; validation must not acquire it again.
        virtual ProductStatus CheckSource(const Uuid &, const FileSystemPtr &, const FilePath &) const
        {
            return {ProductError::Unsupported, "Publication guard does not validate source mutations"};
        }

        CookBatchProductSink *batchSink = nullptr;
    };

    FilePath ProductFilePath(const Uuid &uuid);
} // namespace sky
