//
// Consumer-owned block encoder interface and cross-DLL registry for Aurora.Cook.
//

#pragma once

#include <aurora/cook/image/ImageBuildConfig.h>
#include <core/environment/Singleton.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace sky::aurora::cook {

    struct ImageBlockEncodeRequest {
        ImageEncode    encode    = ImageEncode::NONE;
        Quality        quality   = Quality::FAST;
        uint32_t       blockSize = 4;
        bool           srgb      = true;
        bool           hasAlpha  = false;
        const uint8_t *srcPixels = nullptr;
        uint32_t       srcStride = 0;
        uint32_t       width     = 0;
        uint32_t       height    = 0;
        uint8_t       *dstBlocks = nullptr;
        uint32_t       dstSize   = 0;
    };

    class IImageBlockEncoder {
    public:
        virtual ~IImageBlockEncoder() = default;

        virtual std::string_view GetEncoderId() const                                                     = 0;
        virtual uint32_t         GetEncoderVersion() const                                                = 0;
        virtual bool             Supports(ImageEncode encode) const                                       = 0;
        virtual bool             Encode(const ImageBlockEncodeRequest &request, std::string &error) const = 0;
    };

    inline std::string FormatMissingBlockEncoderError(ImageEncode encode)
    {
        switch (encode) {
        case ImageEncode::BC7: return "No block encoder registered for BC7; enable SKY_BUILD_TEXCOMP_BC or set encode=NONE";
        case ImageEncode::ASTC: return "No block encoder registered for ASTC; enable SKY_BUILD_TEXCOMP_ASTC or set encode=NONE";
        default: return "No block encoder registered for requested format; enable a texcomp plugin or set encode=NONE";
        }
    }

    class ImageBlockEncoderRegistry : public Singleton<ImageBlockEncoderRegistry> {
        friend class Singleton<ImageBlockEncoderRegistry>;

    public:
        static constexpr size_t ENCODE_SLOT_COUNT = static_cast<size_t>(ImageEncode::END);

        bool Register(ImageEncode encode, std::shared_ptr<IImageBlockEncoder> encoder)
        {
            if (!encoder || !IsValidCompressedEncode(encode) || !encoder->Supports(encode)) {
                return false;
            }
            const std::lock_guard lock(mutex);
            auto                 &slot = encoders[static_cast<size_t>(encode)];
            if (slot) {
                return false;
            }
            slot = std::move(encoder);
            return true;
        }

        bool Unregister(ImageEncode encode, const std::shared_ptr<IImageBlockEncoder> &encoder)
        {
            if (!encoder || !IsValidCompressedEncode(encode)) {
                return false;
            }
            std::shared_ptr<IImageBlockEncoder> retired;
            {
                const std::lock_guard lock(mutex);
                auto                 &slot = encoders[static_cast<size_t>(encode)];
                if (!slot || slot.get() != encoder.get() || slot.owner_before(encoder) || encoder.owner_before(slot)) {
                    return false;
                }
                retired = std::move(slot);
            }
            return true;
        }

        std::shared_ptr<IImageBlockEncoder> Acquire(ImageEncode encode) const
        {
            if (!IsValidCompressedEncode(encode)) {
                return nullptr;
            }
            const std::lock_guard lock(mutex);
            return encoders[static_cast<size_t>(encode)];
        }

        bool HasEncoder(ImageEncode encode) const
        {
            if (!IsValidCompressedEncode(encode)) {
                return false;
            }
            const std::lock_guard lock(mutex);
            return encoders[static_cast<size_t>(encode)] != nullptr;
        }

        uint32_t ComputeFingerprint(uint32_t baseVersion) const
        {
            std::array<std::shared_ptr<IImageBlockEncoder>, ENCODE_SLOT_COUNT> snapshot{};
            bool                                                               hasAny = false;
            {
                const std::lock_guard lock(mutex);
                for (size_t i = static_cast<size_t>(ImageEncode::NONE) + 1u; i < ENCODE_SLOT_COUNT; ++i) {
                    if (encoders[i]) {
                        snapshot[i] = encoders[i];
                        hasAny      = true;
                    }
                }
            }
            if (!hasAny) {
                return baseVersion;
            }

            uint32_t hash = 2166136261u;
            hash          = MixU32(hash, baseVersion);
            for (size_t i = static_cast<size_t>(ImageEncode::NONE) + 1u; i < ENCODE_SLOT_COUNT; ++i) {
                if (!snapshot[i]) {
                    continue;
                }
                const std::string_view id      = snapshot[i]->GetEncoderId();
                const uint32_t         version = snapshot[i]->GetEncoderVersion();
                hash                           = MixU32(hash, static_cast<uint32_t>(i));
                hash                           = MixU32(hash, static_cast<uint32_t>(id.size()));
                hash                           = MixBytes(hash, id.data(), id.size());
                hash                           = MixU32(hash, version);
            }
            return hash == 0u ? 1u : hash;
        }

        uint32_t ComputeFingerprintFor(ImageEncode encode, uint32_t baseVersion) const
        {
            if (!IsValidCompressedEncode(encode)) {
                return baseVersion;
            }
            std::shared_ptr<IImageBlockEncoder> encoder;
            {
                const std::lock_guard lock(mutex);
                encoder = encoders[static_cast<size_t>(encode)];
            }
            if (!encoder) {
                return baseVersion;
            }
            const std::string_view id      = encoder->GetEncoderId();
            const uint32_t         version = encoder->GetEncoderVersion();
            uint32_t               hash    = 2166136261u;
            hash                           = MixU32(hash, baseVersion);
            hash                           = MixU32(hash, static_cast<uint32_t>(encode));
            hash                           = MixU32(hash, static_cast<uint32_t>(id.size()));
            hash                           = MixBytes(hash, id.data(), id.size());
            hash                           = MixU32(hash, version);
            return hash == 0u ? 1u : hash;
        }

    private:
        static bool IsValidCompressedEncode(ImageEncode encode)
        {
            const uint32_t raw = static_cast<uint32_t>(encode);
            return raw > static_cast<uint32_t>(ImageEncode::NONE) && raw < static_cast<uint32_t>(ImageEncode::END);
        }

        static uint32_t MixBytes(uint32_t hash, const void *data, size_t size)
        {
            const auto *bytes = static_cast<const uint8_t *>(data);
            for (size_t i = 0; i < size; ++i) {
                hash ^= bytes[i];
                hash *= 16777619u;
            }
            return hash;
        }

        static uint32_t MixU32(uint32_t hash, uint32_t value)
        {
            const uint8_t bytes[4] = {
                static_cast<uint8_t>(value & 0xFFu),
                static_cast<uint8_t>((value >> 8u) & 0xFFu),
                static_cast<uint8_t>((value >> 16u) & 0xFFu),
                static_cast<uint8_t>((value >> 24u) & 0xFFu),
            };
            return MixBytes(hash, bytes, sizeof(bytes));
        }

        // The singleton owns the lock across DLLs; encoder destruction occurs after unlocking.
        mutable std::mutex                                                 mutex;
        std::array<std::shared_ptr<IImageBlockEncoder>, ENCODE_SLOT_COUNT> encoders{};
    };

} // namespace sky::aurora::cook
