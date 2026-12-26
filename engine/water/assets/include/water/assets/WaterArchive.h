//
// Created on 2026/12/17.
//

#pragma once

#include <memory>
#include <water/WaterCommon.h>
#include <water/WaterSync.h>
#include <water/WaterTypes.h>
#include <water/body/IWaterBody.h>

namespace sky {
    class BinaryInputArchive;
    class BinaryOutputArchive;
    class SerializationContext;
} // namespace sky

namespace sky::water {
    WaterStatus SaveWaterPreset(BinaryOutputArchive &archive, const WaterGlobalState &value);
    WaterStatus LoadWaterPreset(BinaryInputArchive &archive, WaterGlobalState &out);
    WaterStatus SaveWaterBody(BinaryOutputArchive &archive, const IWaterBody &value);
    WaterStatus LoadWaterBody(BinaryInputArchive &archive, std::unique_ptr<IWaterBody> &out);
    WaterStatus SaveWaterCheckpoint(BinaryOutputArchive &archive, const WaterCheckpoint &value);
    WaterStatus LoadWaterCheckpoint(BinaryInputArchive &archive, WaterCheckpoint &out);
    WaterStatus SaveWaterSyncState(BinaryOutputArchive &archive, const WaterSessionSyncState &value);
    WaterStatus LoadWaterSyncState(BinaryInputArchive &archive, WaterSessionSyncState &out);
    void        RegisterWaterMetadata(SerializationContext *context);
} // namespace sky::water
