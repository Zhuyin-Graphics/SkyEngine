//
// Created by blues on 2024/6/16.
//

#pragma once

#include <core/environment/Singleton.h>
#include <core/file/FileSystem.h>
#include <core/util/ImmutableBytes.h>

#include <framework/asset/Asset.h>
#include <framework/asset/AssetCatalog.h>
#include <framework/asset/AssetClosure.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetProduct.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/asset/ProductCodec.h>
#include <framework/compression/Compressor.h>

#include <atomic>
#include <deque>
#include <future>
#include <mutex>
#include <shared_mutex>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace sky {

    struct AssetBuildResult;
    class AssetBuilderManager;
    class AssetDependencyGraph;
    class ISourceCatalog;
    enum class AssetLoadPolicy { AllowCook, ProductsOnly, END };

    struct AssetProductData {
        Uuid                 uuid;
        std::string          type;
        std::vector<Uuid>    dependencies;
        std::vector<uint8_t> payload;
        std::vector<uint8_t> bulk;
        std::vector<uint8_t> dependencyFlags;
    };

    class AssetLoadRequest {
    public:
        bool IsResolved() const
        {
            return resolved.load(std::memory_order_acquire);
        }
        AssetPtr GetAsset() const
        {
            return IsResolved() ? asset : nullptr;
        }
        AssetLoadError GetError() const
        {
            return IsResolved() ? error : AssetLoadError::None;
        }

    private:
        friend class AssetManager;
        AssetPtr          asset;
        AssetLoadError    error{AssetLoadError::None};
        std::atomic<bool> resolved{false};
    };

    // Canonical lock order (outermost -> innermost):
    // InFlightLoad::mutex -> AssetBuilderManager::configMutex -> AssetDataBase::mutationMutex ->
    // AssetBuilderManager::builderMutex -> AssetDataBase::assetMutex -> bundleMutex / slotMutex ->
    // BulkIoService::mutex -> AssetBase::bulkMutex -> AssetBase::asyncMutex.
    class AssetManager : public Singleton<AssetManager> {
        friend class AssetBuilderManager;

    public:
        using AssetLoadCallback = std::function<void(AssetPtr, AssetLoadError)>;

        AssetManager();
        ~AssetManager() override;

        // The host must drain loads/callbacks first; metadata handlers and their code leases survive sessions.
        bool     ResetRuntimeState();
        uint64_t GetProductChangeSerial() const
        {
            return productChangeSerial.load(std::memory_order_acquire);
        }
        // Strictly monotonic per-UUID generation; advances when uuid (or an upstream dep) is replaced/invalidated.
        uint64_t GetAssetGeneration(const Uuid &uuid) const;
        // Advances per-UUID generations ahead of an external atomic file replace (e.g. CookEngine DDC materialization).
        void MarkProductsReplacing(std::span<const Uuid> products);
        // Returns true if incremental changes since lastSerial fit in the ring buffer (populating outChanged
        // and optionally outDirectChanged); returns false if caller fell behind and must perform a full refresh.
        bool ConsumeProductChanges(uint64_t &lastSerial, std::vector<Uuid> &outChanged, std::vector<Uuid> *outDirectChanged = nullptr) const;
        void SetSourceCatalog(ISourceCatalog *catalog)
        {
            sourceCatalog = catalog;
        }
        // Re-read every bundle's catalog.bin without evicting unrelated cached assets.
        void RefreshProductIndex();
        // Compress product headers with the given codec (LZ4 enabled by default when built-in LZ4 is compiled).
        void SetProductCompression(CompressionMethod method)
        {
            compressionMethod = method;
            compressProducts  = true;
        }
        void DisableProductCompression()
        {
            compressProducts = false;
        }
        bool IsProductCompressionEnabled() const
        {
            return compressProducts;
        }
        CompressionMethod GetProductCompressionMethod() const
        {
            return compressionMethod;
        }
        void AddAssetProductBundle(AssetProductBundle *bundle);
        // Mount or replace a product bundle matching `key` without duplicating keys.
        void MountOrReplaceProductBundle(const FileSystemPtr &fs, const ProductBundleKey &key);
        // Unmount a product bundle matching `key` and invalidate its catalog cache.
        void UnmountProductBundle(const ProductBundleKey &key);
        // Register/unregister a non-host cook output target (invisible to runtime LoadAsset/FindProductPath).
        void RegisterCookOutputTarget(const ProductBundleKey &key, const FileSystemPtr &fs);
        void UnregisterCookOutputTarget(const ProductBundleKey &key);
        // Refresh catalog cache and notify listeners after external materialization (e.g. CookEngine DDC hits).
        void NotifyProductsPublished(std::span<const Uuid> products, const FileSystemPtr &changedBundleFs = {});
        // Look up the filesystem for a named product bundle (empty key returns first bundle).
        FileSystemPtr GetBundleFileSystem(const ProductBundleKey &key) const;
        // Look up an explicitly mounted bundle or cook output target matching a non-empty key without fallback.
        FileSystemPtr FindExplicitBundleFs(const ProductBundleKey &key) const;
        // Remove cooked product files and catalog.bin entries across all writable bundles and notify consumers.
        void RemoveProductsFromWritableBundles(std::span<const Uuid> uuids);
        // Remove a stale logical path mapping from catalog.bin across all writable bundles.
        void RemoveProductPathFromWritableBundles(std::string_view logicalPath);
        void RenameProductPathInWritableBundles(const Uuid &uuid, std::string_view fromPath, std::string_view toPath);
        // Query mounted catalog.bin snapshots without opening product .bin files.
        bool GetCatalogDependencies(const Uuid &uuid, std::vector<AssetCatalogDep> &out) const;
        // Whether a product for the uuid exists in a specific bundle.
        bool HasProduct(const Uuid &uuid, const ProductBundleKey &bundle) const;
        // Offline inspection validates prefix, header, and full bulk checksum without mutating cache.
        ProductStatus
        InspectProduct(const Uuid &uuid, const ProductBundleKey &bundle, AssetProductInspection &out, bool validatePayload = true) const;
        ProductStatus
        InspectProductOrDefault(const Uuid &uuid, const ProductBundleKey &bundle, AssetProductInspection &out, bool validatePayload = true) const
        {
            auto status = InspectProduct(uuid, bundle, out, validatePayload);
            if (!status && !bundle.empty()) {
                status = InspectProduct(uuid, {}, out, validatePayload);
            }
            return status;
        }

        AssetPtr FindAsset(const Uuid &uuid) const;
        AssetPtr FindOrCreateAsset(const Uuid &uuid, const Name &type);

        AssetPtr LoadAsset(const Uuid &uuid, AssetLoadPolicy policy = AssetLoadPolicy::AllowCook, AssetLoadError *outError = nullptr);
        // Non-blocking async single-asset load: runs header I/O on ioPool with zero calling-thread disk I/O.
        std::shared_ptr<AssetLoadRequest> LoadAssetAsync(const Uuid &uuid, AssetLoadPolicy policy = AssetLoadPolicy::ProductsOnly);
        std::shared_ptr<AssetLoadRequest> LoadAssetAsync(const Uuid       &uuid,
                                                         AssetLoadPolicy   policy,
                                                         AssetLoadCallback onResolved);
        // Explicit transitive closure loader: caller owns strong pins and inspects per-node failures/cycles.
        AssetClosureResult LoadAssetClosure(const Uuid &rootUuid, AssetLoadPolicy policy = AssetLoadPolicy::ProductsOnly);
        std::shared_ptr<AssetClosureRequest> LoadAssetClosureAsync(const Uuid &rootUuid, AssetLoadPolicy policy = AssetLoadPolicy::ProductsOnly);
        ProductStatus
        SaveAsset(const AssetPtr &asset, const ProductBundleKey &bundleKey, const std::shared_ptr<const AssetPublicationGuard> &publication = {});
        ProductStatus SaveProducts(std::span<const AssetPtr>                           products,
                                   const ProductBundleKey                             &bundleKey,
                                   const std::shared_ptr<const AssetPublicationGuard> &publication = {});
        // The producer validates its codec payload without requiring a runtime handler.
        ProductStatus SaveProductData(std::span<const AssetProductData>                   products,
                                      const ProductBundleKey                             &bundleKey,
                                      const std::shared_ptr<const AssetPublicationGuard> &publication = {});
        AssetPtr      CreateBuildAsset(const Uuid &uuid, const Name &type) const;
        // The caller exclusively owns fresh build inputs and keeps handler registrations stable for this synchronous call.
        // Returned ready copies never enter the global cache or publish load events.
        ProductStatus
        AdmitTransientProducts(std::span<const AssetPtr> products, std::vector<AssetPtr> &out, AssetAdmissionStats *stats = nullptr) const;
        // Copies and validates fresh owned bytes; an exact handler-owned metadata proof permits later bulk-only reuse.
        ProductStatus SealTransientBulk(const AssetPtr &freshProduct, std::shared_ptr<const ImmutableAssetBulk> &out) const;
        // Caller serializes access to the ready source; metadata/dependencies remain independent and streamed bulk is rejected.
        // Reusing the UUID is only for an unchanged version; modified metadata or dependencies require a new UUID.
        ProductStatus CloneBuildAsset(const AssetPtr &readyProduct, const Uuid &newId, AssetPtr &out) const;

        // Paths normalize lexically; invalid, missing or conflicting logical identities return an invalid UUID.
        Uuid ResolveProductPath(std::string_view path);
        // Also queries the editor catalog when allowed; resolution never starts a cook or load.
        Uuid     ResolveAssetPath(std::string_view path, AssetLoadPolicy policy = AssetLoadPolicy::AllowCook);
        AssetPtr LoadAssetFromPath(const std::string &path, AssetLoadPolicy policy = AssetLoadPolicy::AllowCook);

        template <typename T>
        std::shared_ptr<Asset<T>> LoadAssetFromPath(const std::string &path, AssetLoadPolicy policy = AssetLoadPolicy::AllowCook)
        {
            const auto asset = LoadAssetFromPath(path, policy);
            return asset && asset->GetType() == Name(std::string(AssetTraits<T>::ASSET_TYPE).c_str()) ? std::static_pointer_cast<Asset<T>>(asset)
                                                                                                      : nullptr;
        }

        template <typename T>
        std::shared_ptr<Asset<T>> LoadAsset(const Uuid &uuid, AssetLoadPolicy policy = AssetLoadPolicy::AllowCook)
        {
            const auto asset = LoadAsset(uuid, policy);
            return asset && asset->GetType() == Name(std::string(AssetTraits<T>::ASSET_TYPE).c_str()) ? std::static_pointer_cast<Asset<T>>(asset)
                                                                                                      : nullptr;
        }

        template <HasAssetType T>
        std::shared_ptr<Asset<T>> LoadAsset(const AssetRef<T> &ref, AssetLoadPolicy policy = AssetLoadPolicy::AllowCook)
        {
            return LoadAsset<T>(ref.GetId(), policy);
        }

        template <HasAssetType T>
        std::shared_ptr<Asset<T>> LoadAsset(const SoftAssetRef<T> &ref, AssetLoadPolicy policy = AssetLoadPolicy::AllowCook)
        {
            return LoadAsset<T>(ref.GetId(), policy);
        }

        template <HasAssetType T>
        std::shared_ptr<AssetLoadRequest> LoadAssetAsync(const AssetRef<T> &ref, AssetLoadPolicy policy = AssetLoadPolicy::ProductsOnly)
        {
            return LoadAssetAsync(ref.GetId(), policy);
        }

        template <HasAssetType T>
        std::shared_ptr<AssetLoadRequest> LoadAssetAsync(const SoftAssetRef<T> &ref, AssetLoadPolicy policy = AssetLoadPolicy::ProductsOnly)
        {
            return LoadAssetAsync(ref.GetId(), policy);
        }

        template <typename T>
        std::shared_ptr<Asset<T>> FindAsset(const Uuid &uuid) const
        {
            const auto asset = FindAsset(uuid);
            return asset && asset->GetType() == Name(std::string(AssetTraits<T>::ASSET_TYPE).c_str()) ? std::static_pointer_cast<Asset<T>>(asset)
                                                                                                      : nullptr;
        }

        template <HasAssetType T>
        std::shared_ptr<Asset<T>> FindAsset(const AssetRef<T> &ref) const
        {
            return FindAsset<T>(ref.GetId());
        }

        template <HasAssetType T>
        std::shared_ptr<Asset<T>> FindAsset(const SoftAssetRef<T> &ref) const
        {
            return FindAsset<T>(ref.GetId());
        }

        template <typename T>
        std::shared_ptr<Asset<T>> FindOrCreateAsset(const Uuid &uuid)
        {
            return std::static_pointer_cast<Asset<T>>(FindOrCreateAsset(uuid, Name(std::string(AssetTraits<T>::ASSET_TYPE).c_str())));
        }

        FilePtr OpenFile(const Uuid &uuid) const;

        // Build the runtime dependency graph from mounted catalog.bin bundles and loaded product assets.
        void BuildDependencyGraph(AssetDependencyGraph &graph) const;

        void RegisterAssetHandler(const std::string_view &type, AssetHandlerBase *handler);
        template <class T>
        void RegisterAssetHandler()
        {
            RegisterAssetHandler(AssetTraits<T>::ASSET_TYPE, new AssetHandler<T>());
        }

    private:
        struct TransientAdmissionBatch;
        struct InFlightLoad {
            std::mutex mutex;
            uint32_t   waiters = 0;
        };
        struct ProductChangeEntry {
            uint64_t          serial = 0;
            std::vector<Uuid> directUuids;
            std::vector<Uuid> uuids;
        };

        ProductStatus        ValidateTransientBatch(std::span<const AssetPtr> products, TransientAdmissionBatch &batch) const;
        static ProductStatus TopologicalTransientAdmission(TransientAdmissionBatch &batch);
        static void          PublishTransientAdmission(TransientAdmissionBatch &batch, std::vector<AssetPtr> &out, AssetAdmissionStats *stats);

        Uuid                       FindProductPath(std::string_view canonical);
        std::vector<FileSystemPtr> SnapshotBundleFileSystems(bool writableOnly = false) const;
        std::vector<FileSystemPtr> SnapshotWritableBundleAndCookFileSystems() const;
        ProductStatus              RecoverPendingProductTransaction(const FileSystemPtr &fs, bool sweepOrphanBackups, bool lockAlreadyHeld);
        bool                         ReadHeaderAndBindBulk(const Uuid            &uuid,
                                                           uint64_t               observedGen,
                                                           AssetProductInspection &outHeader,
                                                           BulkSliceRef          &outSlice,
                                                           BulkBackingTokenPtr   &outToken,
                                                           AssetLoadError        &outError,
                                                           bool                  &outRetry) const;
        FilePtr                      OpenProductForRead(const Uuid &uuid, FileSystemPtr &outBundleFs, BulkBackingTokenPtr &outSnapshotToken) const;
        uint64_t GetAssetGenerationLocked(const Uuid &uuid) const;
        void     UpdateRegisteredDepsLocked(const Uuid &id, std::span<const Uuid> deps);
        void     UnregisterDepsLocked(const Uuid &id);
        void     SweepExpiredAssetsLocked();
        void     NotifyProductsChanged(std::span<const Uuid> products, const FileSystemPtr &changedBundleFs = {});

        std::shared_ptr<InFlightLoad> AcquireLoadSlot(const Uuid &uuid);
        void                          ReleaseLoadSlot(const Uuid &uuid, const std::shared_ptr<InFlightLoad> &slot);

        void OnCookFinished(const AssetBuildResult &result);
        void CompleteCookMember(const AssetBuildResult &result);
        void ScheduleAssetDecode(const AssetPtr &asset, IStreamArchivePtr payload, AssetLoadBarrierPtr barrier);
        bool LoadInto(const AssetPtr &asset, const IStreamArchivePtr &payload);
        void FinalizeLoad(AssetPtr asset, bool success, AssetLoadError error, const AssetLoadBarrierPtr &barrier);

        FileSystemPtr GetBundleFs(const ProductBundleKey &key) const;
        ProductStatus EncodeProduct(const AssetPtr &asset, std::vector<uint8_t> &out) const;

        struct EncodedProduct {
            Uuid                 uuid;
            std::string          type;
            std::vector<uint8_t> bytes;
            std::vector<Uuid>    dependencies;
            std::vector<uint8_t> dependencyFlags;
            uint32_t             flags          = 0;
            uint64_t             headerSize     = 0;
            uint64_t             bulkSize       = 0;
            uint64_t             headerChecksum = 0;
            uint64_t             bulkChecksum   = 0;
        };
        ProductStatus PublishProducts(std::span<const EncodedProduct>                     products,
                                      const ProductBundleKey                             &bundleKey,
                                      const std::shared_ptr<const AssetPublicationGuard> &publication);

        std::atomic<uint64_t> productChangeSerial{0};
        std::atomic<uint64_t> nextAssetGeneration{1};
        // Weak-tracked by AssetBuilderManager so local AssetManager teardown never leaves dangling pointers.
        std::shared_ptr<int> lifetimeToken     = std::make_shared<int>(0);
        ISourceCatalog      *sourceCatalog     = nullptr;
        bool                 compressProducts  = false;
        CompressionMethod    compressionMethod = CompressionMethod::LZ4;

        mutable std::shared_mutex                                   handlerMutex;
        std::unordered_map<Name, std::unique_ptr<AssetHandlerBase>> assetHandlers;

        mutable std::shared_mutex                        bundleMutex;
        std::vector<std::unique_ptr<AssetProductBundle>> bundles;
        std::unordered_map<ProductBundleKey, FileSystemPtr> cookOutputTargets;

        // Per-bundle binary SCAT v2 catalog.bin cache (internally thread-safe).
        mutable AssetCatalogCache productCatalogs;

        struct PendingCook {
            std::unordered_set<std::string> targets;
            AssetLoadBarrierPtr             completion;
            Uuid                            owner;
            AssetPtr                        placeholder;
            Uuid                            requestId;
            uint64_t                        dispatchGeneration      = 0;
            uint64_t                        ownerDispatchGeneration = 0;
        };

        // Short-lived mutex: NEVER held across disk I/O, thread joins, or callbacks.
        mutable std::mutex                                    slotMutex;
        uint64_t                                              resetEpoch = 1;
        std::unordered_map<Uuid, uint64_t>                    assetGenerations;
        std::unordered_map<Uuid, std::weak_ptr<AssetBase>>    assets;
        std::unordered_map<Uuid, std::weak_ptr<InFlightLoad>>           inflightSlots;
        std::unordered_map<Uuid, std::vector<Uuid>>                     registeredForwardDeps;
        std::unordered_map<Uuid, std::unordered_set<Uuid>>              reverseDeps;
        std::unordered_map<Uuid, PendingCook>                           pendingJobs;
        std::unordered_map<std::string, Uuid>                           pendingOwners;
        std::deque<ProductChangeEntry>                                  changeFeed;
        static constexpr size_t                                         MAX_CHANGE_FEED = 256;
    };

} // namespace sky
