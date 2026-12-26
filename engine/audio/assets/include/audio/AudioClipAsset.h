//
// Created on 2026/09/21.
//

#pragma once

#include <audio/AudioClip.h>
#include <framework/asset/Asset.h>
#include <framework/asset/AssetCommon.h>

#include <memory>

namespace sky {

    class BinaryInputArchive;
    class BinaryOutputArchive;

    struct AudioClipData {
        static constexpr uint32_t MAGIC           = 0x43445541; // "AUDC"
        static constexpr uint32_t CURRENT_VERSION = 1;

        AudioClipDesc desc;
        uint64_t      encodedOffset = 0;
        uint64_t      encodedSize   = 0;

        bool ValidateBulk(uint64_t bulkSize) const
        {
            return encodedOffset <= bulkSize && encodedSize <= bulkSize - encodedOffset;
        }

        void Load(BinaryInputArchive &archive);
        void Save(BinaryOutputArchive &archive) const;
    };

    using AudioClipAssetPtr = std::shared_ptr<Asset<AudioClip>>;

    template <>
    struct AssetTraits<AudioClip> {
        using DataType                                   = AudioClipData;
        static constexpr std::string_view ASSET_TYPE     = "AudioClip";
        static constexpr SerializeType    SERIALIZE_TYPE = SerializeType::BIN;
    };

} // namespace sky
