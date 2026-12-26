//
// Created on 2026/09/21.
//

#pragma once

#include <navigation/NaviMesh.h>

#include <cstdint>
#include <vector>

namespace sky {
    class BinaryInputArchive;
    class BinaryOutputArchive;
    class SerializationContext;
} // namespace sky

namespace sky::ai {

    enum class NaviMeshExportMode : uint32_t { Tiled = 0, Full, END };

    struct NaviMeshBuildParams {
        static constexpr uint32_t CURRENT_VERSION = 3;

        NaviAgentConfig    agent;
        NaviMeshResolution resolution;
        AABB               bounds;
        float              maxSimplificationError = NaviDefaults::MAX_SIMPLIFICATION_ERROR;
        int32_t            borderSize             = 0;
        uint32_t           version                = CURRENT_VERSION;
        int32_t            tileVoxels             = 0;
        uint32_t           maxTiles               = NaviDefaults::MAX_TILES;
    };

    struct NaviMeshTilePayload {
        int32_t              tx    = 0;
        int32_t              ty    = 0;
        uint32_t             layer = 0;
        std::vector<uint8_t> data;
    };

    // Compact v3 header entry locating one tile Detour blob inside the SPRD product bulk section.
    struct NaviMeshTileBulkEntry {
        int32_t  tx         = 0;
        int32_t  ty         = 0;
        uint32_t layer      = 0;
        uint64_t bulkOffset = 0;
        uint64_t bulkSize   = 0;
    };

    // Backend-agnostic nav mesh asset v3 header + transient build payloads (Detour blobs live in SPRD bulk).
    struct NaviMeshData {
        NaviMeshExportMode                 mode = NaviMeshExportMode::Tiled;
        NaviMeshBuildParams                params;
        std::vector<NaviMeshTileBulkEntry> tileTable;
        uint64_t                           fullDataOffset = 0;
        uint64_t                           fullDataSize   = 0;
        std::vector<NaviOffMeshLink>       offMeshLinks;
        // Transient build/in-memory blobs packed into bulk via PackNaviMeshBulk; not serialized in v3 headers.
        std::vector<NaviMeshTilePayload>   tiles;
        std::vector<uint8_t>               fullData;

        bool ValidateBulk(uint64_t bulkSize) const;

        void Load(BinaryInputArchive &archive);
        void Save(BinaryOutputArchive &archive) const;

        static void Reflect(SerializationContext *context);
    };

} // namespace sky::ai
