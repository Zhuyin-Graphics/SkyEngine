//
// Created on 2026/12/23.
//

#pragma once

#include <aurora/adaptor/renderer/SceneAssetSource.h>

#include <cstdint>
#include <span>
#include <variant>

namespace sky::aurora::detail {

    bool ComputeSceneImageBulkSpan(const Asset<Texture> &asset,
                                   RendererInfo          info,
                                   SceneImageUsage       usage,
                                   bool                 &outNeedsBulk,
                                   uint64_t             &outOffset,
                                   uint64_t             &outSize,
                                   RendererError        &outError);

    std::variant<RendererError, RenderResourcePayload> ConvertSceneImageWithBulk(const Asset<Texture>    &asset,
                                                                                 RendererInfo             info,
                                                                                 SceneImageUsage          usage,
                                                                                 std::span<const uint8_t> bulkBytes,
                                                                                 uint64_t                 bulkBaseOffset);

} // namespace sky::aurora::detail
