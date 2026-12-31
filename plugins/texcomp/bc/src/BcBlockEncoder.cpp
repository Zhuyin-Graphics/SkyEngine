//
// Pure-C++ BC7 block encoder backed by bc7enc_rdo (see BcBlockEncoder.h).
//

#include <texcomp/bc/BcBlockEncoder.h>

#include <bc7enc_rdo/bc7enc.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace sky::texcomp {

    namespace {

        constexpr uint32_t BC7_BLOCK_DIM          = 4u;
        constexpr uint32_t BC7_BLOCK_BYTES        = BC7ENC_BLOCK_SIZE;
        constexpr uint32_t BC7_PARALLEL_BLOCK_MIN = 1024u;
        constexpr uint32_t BC7_PARALLEL_MIN_ROWS  = 8u;
        constexpr uint32_t BC7_ENCODER_VERSION    = 1u;

        void EnsureBc7EncInitialized()
        {
            static std::atomic<bool> initialized{false};
            if (initialized.load(std::memory_order_acquire)) {
                return;
            }
            static std::mutex     initMutex;
            const std::lock_guard lock(initMutex);
            if (!initialized.load(std::memory_order_relaxed)) {
                bc7enc_compress_block_init();
                initialized.store(true, std::memory_order_release);
            }
        }

        constexpr uint32_t BC7_ALPHA_WEIGHT_PERCEPTUAL        = 256u;
        constexpr uint32_t BC7_ALPHA_WEIGHT_LINEAR            = 16u;
        constexpr float    BC7_ALPHA_MODE7_PENALTY_PERCEPTUAL = 1.15f;
        constexpr float    BC7_ALPHA_MODE7_PENALTY_LINEAR     = 1.5f;

        bc7enc_compress_block_params BuildParams(aurora::cook::Quality quality, bool srgb, bool hasAlpha)
        {
            bc7enc_compress_block_params params{};
            bc7enc_compress_block_params_init(&params);

            if (srgb) {
                bc7enc_compress_block_params_init_perceptual_weights(&params);
            } else {
                bc7enc_compress_block_params_init_linear_weights(&params);
            }

            switch (quality) {
            case aurora::cook::Quality::ULTRA_FAST:
                params.m_uber_level                             = 0;
                params.m_max_partitions                         = 4;
                params.m_try_least_squares                      = true;
                params.m_mode17_partition_estimation_filterbank = true;
                break;
            case aurora::cook::Quality::VERY_FAST:
                params.m_uber_level                             = 0;
                params.m_max_partitions                         = 16;
                params.m_try_least_squares                      = true;
                params.m_mode17_partition_estimation_filterbank = true;
                break;
            case aurora::cook::Quality::FAST:
                params.m_uber_level                             = 1;
                params.m_max_partitions                         = 32;
                params.m_try_least_squares                      = true;
                params.m_mode17_partition_estimation_filterbank = true;
                break;
            case aurora::cook::Quality::BASIC:
                params.m_uber_level                             = 2;
                params.m_max_partitions                         = BC7ENC_MAX_PARTITIONS;
                params.m_try_least_squares                      = true;
                params.m_mode17_partition_estimation_filterbank = true;
                break;
            case aurora::cook::Quality::SLOW:
                params.m_uber_level                             = BC7ENC_MAX_UBER_LEVEL;
                params.m_max_partitions                         = BC7ENC_MAX_PARTITIONS;
                params.m_try_least_squares                      = true;
                params.m_mode17_partition_estimation_filterbank = false;
                break;
            case aurora::cook::Quality::END: break;
            }

            params.m_force_alpha = hasAlpha;
            if (hasAlpha) {
                // Balance alpha priority with RGB weights and gently penalize coarse 5-bit-alpha mode 7.
                params.m_weights[3]         = srgb ? BC7_ALPHA_WEIGHT_PERCEPTUAL : BC7_ALPHA_WEIGHT_LINEAR;
                params.m_mode7_error_weight = srgb ? BC7_ALPHA_MODE7_PENALTY_PERCEPTUAL : BC7_ALPHA_MODE7_PENALTY_LINEAR;
            }
            return params;
        }

        void EncodeBlockRows(const uint8_t                      *srcPixels,
                             uint32_t                            srcStride,
                             uint8_t                            *dstBlocks,
                             uint32_t                            blocksX,
                             uint32_t                            rowBegin,
                             uint32_t                            rowEnd,
                             const bc7enc_compress_block_params &params)
        {
            uint8_t blockPixels[BC7_BLOCK_DIM * BC7_BLOCK_DIM * 4u];
            for (uint32_t by = rowBegin; by < rowEnd; ++by) {
                const uint8_t *blockRowSrc = srcPixels + static_cast<size_t>(by) * BC7_BLOCK_DIM * srcStride;
                uint8_t       *blockRowDst = dstBlocks + static_cast<size_t>(by) * blocksX * BC7_BLOCK_BYTES;
                for (uint32_t bx = 0; bx < blocksX; ++bx) {
                    const uint8_t *src = blockRowSrc + static_cast<size_t>(bx) * BC7_BLOCK_DIM * 4u;
                    for (uint32_t r = 0; r < BC7_BLOCK_DIM; ++r) {
                        std::memcpy(blockPixels + static_cast<size_t>(r) * BC7_BLOCK_DIM * 4u, src + static_cast<size_t>(r) * srcStride,
                                    BC7_BLOCK_DIM * 4u);
                    }
                    bc7enc_compress_block(blockRowDst + static_cast<size_t>(bx) * BC7_BLOCK_BYTES, blockPixels, &params);
                }
            }
        }

        class BcBlockEncoder final : public aurora::cook::IImageBlockEncoder {
        public:
            std::string_view GetEncoderId() const override
            {
                return "bc7enc_rdo";
            }

            uint32_t GetEncoderVersion() const override
            {
                return BC7_ENCODER_VERSION;
            }

            bool Supports(aurora::cook::ImageEncode encode) const override
            {
                return encode == aurora::cook::ImageEncode::BC7;
            }

            bool Encode(const aurora::cook::ImageBlockEncodeRequest &request, std::string &error) const override
            {
                error.clear();
                if (request.encode != aurora::cook::ImageEncode::BC7) {
                    error = "BC7 block encoder only supports ImageEncode::BC7";
                    return false;
                }
                if (static_cast<uint32_t>(request.quality) >= static_cast<uint32_t>(aurora::cook::Quality::END)) {
                    error = "BC7 block encoder received out-of-range Quality";
                    return false;
                }
                if (request.srcPixels == nullptr || request.dstBlocks == nullptr) {
                    error = "BC7 block encoder requires non-null source and destination buffers";
                    return false;
                }
                if (request.width == 0 || request.height == 0 || (request.width % BC7_BLOCK_DIM) != 0 || (request.height % BC7_BLOCK_DIM) != 0) {
                    error = "BC7 block encoder requires non-zero dimensions that are multiples of 4";
                    return false;
                }
                const uint64_t minStride = static_cast<uint64_t>(request.width) * 4u;
                if (static_cast<uint64_t>(request.srcStride) < minStride) {
                    error = "BC7 block encoder source stride is smaller than width * 4";
                    return false;
                }

                const uint64_t blocksX64     = request.width / BC7_BLOCK_DIM;
                const uint64_t blocksY64     = request.height / BC7_BLOCK_DIM;
                const uint64_t totalBlocks64 = blocksX64 * blocksY64;
                const uint64_t requiredBytes = totalBlocks64 * BC7_BLOCK_BYTES;
                if (static_cast<uint64_t>(request.dstSize) < requiredBytes) {
                    error = "BC7 block encoder destination buffer is smaller than required block payload";
                    return false;
                }

                EnsureBc7EncInitialized();

                const bc7enc_compress_block_params params  = BuildParams(request.quality, request.srgb, request.hasAlpha);
                const uint32_t                     blocksX = static_cast<uint32_t>(blocksX64);
                const uint32_t                     blocksY = static_cast<uint32_t>(blocksY64);

                const uint32_t hwThreads = std::thread::hardware_concurrency();
                if (totalBlocks64 >= BC7_PARALLEL_BLOCK_MIN && blocksY >= BC7_PARALLEL_MIN_ROWS && hwThreads > 1u) {
                    const uint32_t           workerCount = std::min(blocksY, hwThreads);
                    std::vector<std::thread> workers;
                    workers.reserve(workerCount - 1u);

                    uint32_t rowStart = 0;
                    for (uint32_t w = 0; w < workerCount - 1u; ++w) {
                        const uint32_t rows   = (blocksY - rowStart) / (workerCount - w);
                        const uint32_t rowEnd = rowStart + rows;
                        workers.emplace_back(EncodeBlockRows, request.srcPixels, request.srcStride, request.dstBlocks, blocksX, rowStart, rowEnd,
                                             std::cref(params));
                        rowStart = rowEnd;
                    }
                    EncodeBlockRows(request.srcPixels, request.srcStride, request.dstBlocks, blocksX, rowStart, blocksY, params);
                    for (auto &worker : workers) {
                        worker.join();
                    }
                } else {
                    EncodeBlockRows(request.srcPixels, request.srcStride, request.dstBlocks, blocksX, 0u, blocksY, params);
                }

                return true;
            }
        };

    } // namespace

    std::shared_ptr<aurora::cook::IImageBlockEncoder> CreateBcBlockEncoder()
    {
        return std::make_shared<BcBlockEncoder>();
    }

} // namespace sky::texcomp
