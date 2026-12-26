//
// Created by Zach on 2022/8/8.
//

#pragma once

#include <core/archive/StreamArchive.h>
#include <core/file/FileSystem.h>
#include <core/name/Name.h>
#include <core/template/ReferenceObject.h>
#include <core/util/Macros.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetProduct.h>
#include <framework/asset/AssetRef.h>
#include <framework/asset/BulkIoService.h>
#include <framework/serialization/BinaryArchive.h>
#include <framework/serialization/JsonArchive.h>

#include <atomic>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace sky {

    class AssetBase;
    using AssetPtr = std::shared_ptr<AssetBase>;

    struct AssetAdmissionStats {
        uint64_t fullBulkValidations = 0;
        uint64_t copiedBulkBytes     = 0;
    };

    // Only checked admission/sealing creates this owned backing; sharing it does not make an Asset wrapper immutable.
    class ImmutableAssetBulk final {
    public:
        std::span<const uint8_t> Bytes() const
        {
            return bytes;
        }
        uint64_t RetainedBytes() const
        {
            return sizeof(ImmutableAssetBulk) + bytes.capacity() + validationKey.capacity();
        }

    private:
        friend class AssetManager;
        ImmutableAssetBulk() = default;
        std::vector<uint8_t>        bytes;
        std::vector<uint8_t>        validationKey;
        std::shared_ptr<const char> validationOwner;
    };

    class AssetBase {
    public:
        AssetBase() = default;

        virtual ~AssetBase() = default;

        enum class Status : uint32_t { INITIAL, LOADING, LOADED, FAILED };

        void SetUuid(const Uuid &id)
        {
            uuid = id;
        }
        const Uuid &GetUuid() const
        {
            return uuid;
        }

        void SetType(const Name &val)
        {
            type = val;
        }
        const Name &GetType() const
        {
            return type;
        }

        Status GetStatus() const
        {
            return status.load(std::memory_order_acquire);
        }
        bool IsLoaded() const
        {
            return status.load(std::memory_order_acquire) == Status::LOADED;
        }
        AssetLoadError GetLoadError() const
        {
            return loadError.load(std::memory_order_acquire);
        }
        const Uuid &GetInstanceId() const
        {
            return instanceId;
        }
        uint64_t GetRevision() const
        {
            return revision;
        }

        void                     AddDependencies(const Uuid &id, bool isSoft = false);
        void                     ResetDependencies();
        std::span<const Uuid>    GetDependencies() const
        {
            return dependencies;
        }
        std::span<const uint8_t> GetDependencyFlags() const
        {
            return dependencyFlags;
        }
        // Blocks until the asset reaches LOADED or FAILED.
        // MUST NOT be called from AssetExecutor ioPool or loaderPool worker threads.
        void BlockUntilLoaded() const;
        // Registers a callback invoked once when the asset reaches LOADED or FAILED (immediately if already terminal).
        void AddCompletionCallback(std::function<void()> callback);

        // ---- bulk payload (build side: opaque bytes appended after the header) ----
        // The per-resource layout (offsets/sizes) lives in the asset's typed header;
        // the bulk is addressed by those (see ReadBulk).
        void                                             AddBulk(const void *data, size_t size);
        ProductStatus                                    SetImmutableBulk(std::shared_ptr<const ImmutableAssetBulk> payload);
        const std::shared_ptr<const ImmutableAssetBulk> &GetImmutableBulk() const
        {
            return immutableBulk;
        }
        std::span<const uint8_t> GetBuildBulk() const
        {
            return immutableBulk ? immutableBulk->Bytes() : std::span<const uint8_t>(bulk);
        }
        // ---- bulk payload (load side: handle-free BulkSliceRef backed by BulkIoService) ----
        bool HasBulk() const
        {
            std::lock_guard<std::mutex> lock(bulkMutex);
            return immutableBulk != nullptr || !bulk.empty() || (bulkToken != nullptr && bulkSlice.IsValid());
        }
        uint64_t GetBulkSize() const
        {
            std::lock_guard<std::mutex> lock(bulkMutex);
            if (immutableBulk) {
                return immutableBulk->Bytes().size();
            }
            if (!bulk.empty()) {
                return bulk.size();
            }
            return bulkToken != nullptr ? bulkSlice.size : 0;
        }
        std::vector<uint8_t> ReadBulk(uint64_t offset, uint64_t size) const;
        void                 ReadBulkAsync(uint64_t                                  offset,
                                           uint64_t                                  size,
                                           std::function<void(std::vector<uint8_t>)> onReady,
                                           BulkReadTokenPtr                          cancelToken = {},
                                           BulkIoPriority                            priority    = BulkIoPriority::Normal) const;
        // Releases the bulk backing token once a consumer has uploaded or extracted the data.
        void ReleaseBulk();

        virtual const uint8_t *GetData() const = 0;

        // Copy the wait handle (safe to hold/await after the caller releases any external lock).
        std::shared_future<void> GetWaitHandle() const
        {
            std::lock_guard<std::mutex> lock(asyncMutex);
            return waitHandle;
        }

        void SetWaitHandle(std::shared_future<void> handle)
        {
            std::lock_guard<std::mutex> lock(asyncMutex);
            waitHandle = std::move(handle);
        }

    protected:
        friend class AssetManager;

        Uuid                        instanceId = Uuid::Create();
        Uuid                        uuid;
        Name                        type;
        std::vector<Uuid>           dependencies;
        std::vector<uint8_t>        dependencyFlags;
        std::vector<AssetPtr>       depAssets;
        std::shared_ptr<const char> constructionOwner;

        // build side
        std::vector<uint8_t>                      bulk;
        std::shared_ptr<const ImmutableAssetBulk> immutableBulk;
        // load side (handle-free BulkSliceRef + RAII BulkBackingToken managed by BulkIoService)
        void BindBulkSlice(const BulkSliceRef &slice, BulkBackingTokenPtr token);

        BulkSliceRef        bulkSlice;
        BulkBackingTokenPtr bulkToken;
        uint64_t            revision   = 1;
        uint64_t            generation = 0;
        mutable std::mutex  bulkMutex;

        std::atomic<Status>                status    = Status::INITIAL;
        std::atomic<AssetLoadError>        loadError = AssetLoadError::None;
        mutable std::mutex                 asyncMutex;
        std::shared_future<void>           waitHandle;
        std::vector<std::function<void()>> completionCallbacks;
    };

    template <typename T>
    class Asset : public AssetBase {
    public:
        Asset() = default;

        ~Asset() override = default;

        using DataType = typename AssetTraits<T>::DataType;

        const DataType &Data() const
        {
            return data;
        }
        DataType &Data()
        {
            return data;
        }

        template <typename Func>
        CounterPtr<T> GetOrCreateResource(Func &&createFn)
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (cacheObject) {
                return cacheObject;
            }

            cacheObject = createFn(*this);
            return cacheObject;
        }

        const uint8_t *GetData() const override
        {
            return reinterpret_cast<const uint8_t *>(&data);
        }

    private:
        friend class AssetManager;

        DataType data;

        mutable std::mutex mutex;
        CounterPtr<T>      cacheObject;
    };

    class AssetHandlerBase {
    public:
        AssetHandlerBase() = default;

        virtual ~AssetHandlerBase() = default;

        SKY_DISABLE_COPY(AssetHandlerBase)

        virtual std::shared_ptr<AssetBase> CreateAsset() = 0;

        virtual bool Load(IStreamArchive &archive, const std::shared_ptr<AssetBase> &asset) = 0;

        virtual bool SaveChecked(OStreamArchive &, const std::shared_ptr<AssetBase> &) = 0;

        // Validates typed header bulk slice descriptors against the exact product bulk section size.
        virtual bool ValidateProductBulk(const AssetBase &asset, uint64_t bulkSize) const
        {
            (void)asset;
            (void)bulkSize;
            return true;
        }

        virtual ProductStatus ValidateTransient(const AssetPtr &, std::span<const uint8_t>, std::vector<AssetProductReference> &) const
        {
            return {ProductError::Unsupported, "Asset handler does not support checked transient admission"};
        }
        virtual ProductStatus TransientBulkKey(const AssetPtr &, std::vector<uint8_t> &) const
        {
            return {ProductError::Unsupported, "Asset handler does not provide an exact bulk validation key"};
        }
        virtual ProductStatus ValidateTransientMetadata(const AssetPtr &, uint64_t, std::vector<AssetProductReference> &) const
        {
            return {ProductError::Unsupported, "Asset handler requires complete transient validation"};
        }

    private:
        friend class AssetManager;
        const std::shared_ptr<const char> constructionOwner = std::make_shared<const char>();
    };

    template <typename T>
    class AssetHandler : public AssetHandlerBase {
    public:
        AssetHandler() = default;

        ~AssetHandler() override = default;

        using DataType = typename AssetTraits<T>::DataType;

        static constexpr SerializeType SERIALIZE_TYPE = AssetTraits<T>::SERIALIZE_TYPE;

        std::shared_ptr<AssetBase> CreateAsset() override
        {
            return std::make_shared<Asset<T>>();
        }

        bool Load(IStreamArchive &archive, const std::shared_ptr<AssetBase> &assetBase) override
        {
            auto      asset     = std::static_pointer_cast<Asset<T>>(assetBase);
            DataType &assetData = asset->Data();
            if (SERIALIZE_TYPE == SerializeType::JSON) {
                JsonInputArchive jArchive(archive);
                if (!jArchive.GetError().empty()) {
                    return false;
                }
                jArchive.LoadValueById(&assetData, TypeInfo<DataType>::RegisteredId());
                if (!jArchive.GetError().empty()) {
                    return false;
                }
            } else if (SERIALIZE_TYPE == SerializeType::BIN) {
                BinaryInputArchive bArchive(archive);
                bArchive.LoadObject(&assetData, TypeInfo<DataType>::RegisteredId());
                if (!bArchive.IsValid()) {
                    return false;
                }
            }
            if constexpr (requires { assetData.IsLoadValid(); }) {
                return assetData.IsLoadValid();
            }
            return true;
        }

        bool SaveChecked(OStreamArchive &archive, const std::shared_ptr<AssetBase> &assetBase) override
        {
            if constexpr (SERIALIZE_TYPE != SerializeType::BIN) {
                return false;
            }
            BinaryOutputArchive binary(archive);
            binary.SaveObject(assetBase->GetData(), TypeInfo<DataType>::RegisteredId());
            return binary.IsValid() && archive.GetStream().good();
        }

        bool ValidateProductBulk(const AssetBase &assetBase, uint64_t bulkSize) const override
        {
            const auto &data = static_cast<const Asset<T> &>(assetBase).Data();
            if constexpr (requires { AssetTraits<T>::ValidateProductBulk(data, bulkSize); }) {
                return AssetTraits<T>::ValidateProductBulk(data, bulkSize);
            } else if constexpr (requires { data.ValidateBulk(bulkSize); }) {
                return data.ValidateBulk(bulkSize);
            }
            return true;
        }

        ProductStatus
        ValidateTransient(const AssetPtr &asset, std::span<const uint8_t> bulk, std::vector<AssetProductReference> &references) const override
        {
            if constexpr (requires(const DataType &data) { AssetTraits<T>::ValidateTransient(data, bulk, references); }) {
                return AssetTraits<T>::ValidateTransient(std::static_pointer_cast<Asset<T>>(asset)->Data(), bulk, references);
            }
            return {ProductError::Unsupported, "Asset schema does not support checked transient admission"};
        }
        ProductStatus TransientBulkKey(const AssetPtr &asset, std::vector<uint8_t> &out) const override
        {
            if constexpr (requires(const DataType &data) { AssetTraits<T>::TransientBulkKey(data, out); })
                return AssetTraits<T>::TransientBulkKey(std::static_pointer_cast<Asset<T>>(asset)->Data(), out);
            return {ProductError::Unsupported, "Asset schema does not provide an exact bulk validation key"};
        }
        ProductStatus
        ValidateTransientMetadata(const AssetPtr &asset, uint64_t bulkSize, std::vector<AssetProductReference> &references) const override
        {
            if constexpr (requires(const DataType &data) { AssetTraits<T>::ValidateTransientMetadata(data, bulkSize, references); })
                return AssetTraits<T>::ValidateTransientMetadata(std::static_pointer_cast<Asset<T>>(asset)->Data(), bulkSize, references);
            return {ProductError::Unsupported, "Asset schema requires complete transient validation"};
        }
    };
} // namespace sky
