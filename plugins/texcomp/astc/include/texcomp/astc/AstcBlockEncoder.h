//
// ASTC block encoder factory backed by ARM astc-encoder.
//

#pragma once

#include <aurora/cook/image/IImageBlockEncoder.h>

#include <memory>

namespace sky::texcomp {

    std::shared_ptr<aurora::cook::IImageBlockEncoder> CreateAstcBlockEncoder();

} // namespace sky::texcomp
