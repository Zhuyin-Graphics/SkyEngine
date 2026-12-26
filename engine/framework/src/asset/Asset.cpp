//
// Created by Zach on 2022/8/8.
//

#include <framework/asset/Asset.h>
#include <core/platform/Platform.h>
#include <framework/asset/AssetExecutor.h>

#include <cstring>
#include <limits>

namespace sky {

    const char *AssetLoadErrorToString(AssetLoadError error) noexcept
    {
        switch (error) {
        case AssetLoadError::None: return "None";
        case AssetLoadError::InvalidUuid: return "InvalidUuid";
        case AssetLoadError::MissingProduct: return "MissingProduct";
        case AssetLoadError::InactiveGeneratedProduct: return "InactiveGeneratedProduct";
        case AssetLoadError::CorruptProduct: return "CorruptProduct";
        case AssetLoadError::MissingHandler: return "MissingHandler";
        case AssetLoadError::TypeMismatch: return "TypeMismatch";
        case AssetLoadError::DecodeFailed: return "DecodeFailed";
        case AssetLoadError::CookFailed: return "CookFailed";
        case AssetLoadError::DependencyCycle: return "DependencyCycle";
        case AssetLoadError::Cancelled: return "Cancelled";
        case AssetLoadError::END: break;
        }
        return "Unknown";
    }

    void AssetBase::AddBulk(const void *data, size_t size)
    {
        if (size != 0 && data != nullptr) {
            std::lock_guard<std::mutex> lock(bulkMutex);
            const auto                  original = immutableBulk;
            if (original) {
                const auto previous = original->Bytes();
                bulk.assign(previous.begin(), previous.end());
                immutableBulk.reset();
            }
            const auto *begin = reinterpret_cast<const uint8_t *>(data);
            bulk.insert(bulk.end(), begin, begin + size);
        }
    }

    ProductStatus AssetBase::SetImmutableBulk(std::shared_ptr<const ImmutableAssetBulk> payload)
    {
        std::lock_guard<std::mutex> lock(bulkMutex);
        if (!payload || GetStatus() != Status::INITIAL || !bulk.empty() || bulkToken != nullptr || bulkSlice.IsValid() || GetWaitHandle().valid()) {
            return {ProductError::InvalidData, "Immutable bulk requires a fresh build asset with no mutable or streamed payload"};
        }
        immutableBulk = std::move(payload);
        return {};
    }

    void AssetBase::BindBulkSlice(const BulkSliceRef &slice, BulkBackingTokenPtr token)
    {
        BulkBackingTokenPtr previous;
        {
            std::lock_guard<std::mutex> lock(bulkMutex);
            previous = std::move(bulkToken);
            if (token != nullptr && slice.IsValid()) {
                bulkSlice = slice;
                bulkToken = std::move(token);
            } else {
                bulkSlice = {};
                bulkToken.reset();
            }
        }
        // Drop previous token outside bulkMutex to preserve BulkIoService::mutex -> AssetBase::bulkMutex lock order.
        previous.reset();
    }

    void AssetBase::ReleaseBulk()
    {
        BulkBackingTokenPtr dropped;
        {
            std::lock_guard<std::mutex> lock(bulkMutex);
            dropped   = std::move(bulkToken);
            bulkSlice = {};
        }
        dropped.reset();
    }

    std::vector<uint8_t> AssetBase::ReadBulk(uint64_t offset, uint64_t size) const
    {
        if (size == 0 || size > std::numeric_limits<size_t>::max()) {
            return {};
        }

        BulkSliceRef        slice;
        BulkBackingTokenPtr token;
        {
            std::lock_guard<std::mutex> lock(bulkMutex);
            if (immutableBulk || !bulk.empty()) {
                const auto bytes = GetBuildBulk();
                if (offset > bytes.size() || size > bytes.size() - offset) {
                    return {};
                }
                return {bytes.begin() + static_cast<size_t>(offset), bytes.begin() + static_cast<size_t>(offset + size)};
            }
            slice = bulkSlice;
            token = bulkToken;
        }

        if (!token || !slice.IsValid()) {
            return {};
        }
        std::vector<uint8_t> out;
        if (BulkIoService::Get()->Read(token, slice, offset, size, out) != AssetLoadError::None) {
            return {};
        }
        return out;
    }

    void AssetBase::ReadBulkAsync(uint64_t                                  offset,
                                  uint64_t                                  size,
                                  std::function<void(std::vector<uint8_t>)> onReady,
                                  BulkReadTokenPtr                          cancelToken,
                                  BulkIoPriority                            priority) const
    {
        if (!onReady) {
            return;
        }
        BulkSliceRef                              slice;
        BulkBackingTokenPtr                       token;
        std::shared_ptr<const ImmutableAssetBulk> imm;
        bool                                      hasMutableBulk = false;
        {
            std::lock_guard<std::mutex> lock(bulkMutex);
            imm            = immutableBulk;
            hasMutableBulk = !bulk.empty();
            slice          = bulkSlice;
            token          = bulkToken;
        }

        if (hasMutableBulk) {
            auto bytes = (cancelToken && cancelToken->IsCancelled()) ? std::vector<uint8_t>{} : ReadBulk(offset, size);
            AssetExecutor::Get()->SubmitIoTask([cb = std::move(onReady), data = std::move(bytes), cancelToken = std::move(cancelToken)]() mutable {
                if (cancelToken && cancelToken->IsCancelled()) {
                    data.clear();
                }
                cb(std::move(data));
            });
            return;
        }

        if (imm) {
            AssetExecutor::Get()->SubmitIoTask([imm = std::move(imm),
                                                offset,
                                                size,
                                                cancelToken = std::move(cancelToken),
                                                cb = std::move(onReady)]() mutable {
                std::vector<uint8_t> out;
                if ((!cancelToken || !cancelToken->IsCancelled()) && size != 0 && size <= std::numeric_limits<size_t>::max()) {
                    const auto bytes = imm->Bytes();
                    if (offset <= bytes.size() && size <= bytes.size() - offset) {
                        out.assign(bytes.begin() + static_cast<size_t>(offset), bytes.begin() + static_cast<size_t>(offset + size));
                    }
                }
                cb(std::move(out));
            });
            return;
        }

        BulkReadRequest req;
        req.token       = std::move(token);
        req.slice       = slice;
        req.sliceOffset = offset;
        req.readSize    = size;
        req.priority    = priority;
        req.cancelToken = std::move(cancelToken);
        BulkIoService::Get()->ReadAsync(std::move(req), [cb = std::move(onReady)](BulkReadResult res) mutable {
            cb(res.Succeeded() ? std::move(res.bytes) : std::vector<uint8_t>{});
        });
    }

    void AssetBase::AddDependencies(const Uuid &id, bool isSoft)
    {
        dependencies.emplace_back(id);
        dependencyFlags.emplace_back(isSoft ? ASSET_DEP_FLAG_SOFT : 0u);
    }

    void AssetBase::ResetDependencies()
    {
        dependencies.clear();
        dependencyFlags.clear();
    }

    void AssetBase::BlockUntilLoaded() const
    {
        SKY_ASSERT(!AssetExecutor::IsIoThread() && !AssetExecutor::IsLoaderThread());
        // Copy the handle under asyncMutex, then wait outside it so FinalizeLoad cannot deadlock.
        std::shared_future<void> handle = GetWaitHandle();
        if (handle.valid()) {
            handle.wait();
        }
    }

    void AssetBase::AddCompletionCallback(std::function<void()> callback)
    {
        if (!callback) {
            return;
        }
        bool alreadyTerminal = false;
        {
            std::lock_guard<std::mutex> lock(asyncMutex);
            const Status                current = status.load(std::memory_order_acquire);
            if (current == Status::LOADED || current == Status::FAILED) {
                alreadyTerminal = true;
            } else {
                completionCallbacks.push_back(std::move(callback));
            }
        }
        if (alreadyTerminal) {
            callback();
        }
    }

} // namespace sky
