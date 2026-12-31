//
// Pure-C++ BC7 block encoder factory backed by bc7enc_rdo.
//

#pragma once

#include <aurora/cook/image/IImageBlockEncoder.h>

#include <memory>

namespace sky::texcomp {

    std::shared_ptr<aurora::cook::IImageBlockEncoder> CreateBcBlockEncoder();

} // namespace sky::texcomp
