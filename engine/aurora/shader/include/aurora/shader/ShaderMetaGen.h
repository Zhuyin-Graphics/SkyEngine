//
// Slang-reflection C++ metadata header generator for shader uniform structs and bindings.
//

#pragma once

#include <aurora/rhi/ShaderReflection.h>

#include <cstdint>
#include <string>

namespace sky::aurora {

    class ShaderFileSystem;

    struct ShaderMetaGenRequest {
        std::string       sourcePath;
        std::string       source;
        std::string       namespaceName;
        std::string       passName;
        ShaderFileSystem *fileSystem = nullptr;
    };

    struct ShaderMetaGenResult {
        std::string      header;
        uint64_t         layoutFingerprint = 0;
        ShaderReflection reflection;
        std::string      error;
    };

    // Reflects explicit Slang structs and top-level resource bindings into a deterministic ASCII C++ header.
    bool GenerateShaderMetaHeader(const ShaderMetaGenRequest &request, ShaderMetaGenResult &out);

} // namespace sky::aurora
