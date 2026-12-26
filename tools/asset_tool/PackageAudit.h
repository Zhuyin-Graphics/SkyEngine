//
// C++ deep package auditor (`AssetTool audit --package <dir>`): mounts packaged
// outputs through real runtime CreateBundleFileSystem and validates end-to-end.
//

#pragma once

#include <framework/asset/AssetProduct.h>

#include <filesystem>

namespace sky {

    struct PackageAuditOptions {
        std::filesystem::path packageDir;
        bool                  verifyPayloads = false;
        bool                  shipping       = false;
        bool                  requireShaders = false;
        bool                  allowNoShaders = false;
    };

    ProductStatus RunPackageAudit(const PackageAuditOptions &options);

} // namespace sky
