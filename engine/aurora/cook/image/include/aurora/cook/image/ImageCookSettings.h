//
// Reflected image cook settings (see ImageBuildConfig.h).
//

#pragma once

#include <aurora/cook/image/ImageBuildConfig.h>

namespace sky::aurora::cook {

    using ImageCookSettings = ImageBuildConfig;

    // Owned by the Aurora.Cook metadata phase; consumers only bind instances.
    void RegisterImageCookSettings();

} // namespace sky::aurora::cook
