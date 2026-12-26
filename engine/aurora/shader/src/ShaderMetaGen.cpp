//
// Slang-reflection C++ metadata header generator implementation.
//

#include <aurora/shader/ShaderMetaGen.h>

#include "SlangReflectionExtractor.h"
#include "SlangSessionPool.h"

#include <aurora/rhi/ShaderArtifact.h>
#include <aurora/shader/ShaderCompile.h>
#include <aurora/shader/ShaderFileSystem.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace sky::aurora {

    namespace {
        bool Fail(std::string &error, const std::string &message)
        {
            error = message;
            return false;
        }

        bool IsValidIdentifier(std::string_view name)
        {
            if (name.empty()) {
                return false;
            }
            const unsigned char first = static_cast<unsigned char>(name.front());
            if (!(std::isalpha(first) || first == '_')) {
                return false;
            }
            for (size_t i = 1; i < name.size(); ++i) {
                const unsigned char ch = static_cast<unsigned char>(name[i]);
                if (!(std::isalnum(ch) || ch == '_')) {
                    return false;
                }
            }
            return true;
        }

        bool IsValidNamespace(std::string_view ns)
        {
            if (ns.empty()) {
                return false;
            }
            size_t pos = 0;
            while (pos < ns.size()) {
                const size_t sep  = ns.find("::", pos);
                const auto   part = sep == std::string_view::npos ? ns.substr(pos) : ns.substr(pos, sep - pos);
                if (!IsValidIdentifier(part)) {
                    return false;
                }
                if (sep == std::string_view::npos) {
                    break;
                }
                pos = sep + 2;
                if (pos == ns.size()) {
                    return false;
                }
            }
            return true;
        }

        struct CppFieldDesc {
            std::string cppType;
            uint32_t    size       = 0;
            uint32_t    alignment  = 0;
            uint32_t    arrayCount = 0;
        };

        bool MapMemberToPortableCpp(const ShaderBlockMember &member, CppFieldDesc &out, std::string &error)
        {
            out = {};
            switch (member.kind) {
            case ShaderTypeKind::SCALAR:
                if (member.scalarType == ShaderScalarType::FLOAT) {
                    out = {"float", 4, 4, 0};
                    return true;
                }
                if (member.scalarType == ShaderScalarType::INT) {
                    out = {"int32_t", 4, 4, 0};
                    return true;
                }
                if (member.scalarType == ShaderScalarType::UINT) {
                    out = {"uint32_t", 4, 4, 0};
                    return true;
                }
                return Fail(error, "Unsupported portable GPU struct scalar member '" + member.name + "' (bool is forbidden)");

            case ShaderTypeKind::VECTOR:
                if (member.cols == 2 && member.scalarType == ShaderScalarType::FLOAT) {
                    out = {"::sky::Vector2", 8, 8, 0};
                    return true;
                }
                if (member.cols == 4 && member.scalarType == ShaderScalarType::FLOAT) {
                    out = {"::sky::Vector4", 16, 16, 0};
                    return true;
                }
                if (member.cols == 4 && member.scalarType == ShaderScalarType::INT) {
                    out = {"std::array<int32_t, 4>", 16, 16, 0};
                    return true;
                }
                if (member.cols == 4 && member.scalarType == ShaderScalarType::UINT) {
                    out = {"std::array<uint32_t, 4>", 16, 16, 0};
                    return true;
                }
                return Fail(error, "Unsupported portable GPU struct vector member '" + member.name +
                                       "' (only float2, float4, int4, and uint4 are permitted; float3 and bool vectors are forbidden)");

            case ShaderTypeKind::MATRIX:
                if (member.rows == 4 && member.cols == 4 && member.scalarType == ShaderScalarType::FLOAT &&
                    member.matrixLayout == ShaderMatrixLayout::COLUMN_MAJOR && member.matrixStride == 16 && member.size == 64) {
                    out = {"::sky::Matrix4", 64, 16, 0};
                    return true;
                }
                return Fail(error, "Unsupported portable GPU struct matrix member '" + member.name +
                                       "' (only column-major float4x4 with stride 16 is permitted)");

            case ShaderTypeKind::ARRAY:
                if (member.arrayCount == 0 || member.arrayCount > 4096) {
                    return Fail(error, "Unsupported uniform array count for member '" + member.name + "'");
                }
                if (member.rows == 1 && member.cols == 4 && member.scalarType == ShaderScalarType::FLOAT && member.arrayStride == 16) {
                    out = {"::sky::Vector4", 16u * member.arrayCount, 16, member.arrayCount};
                    return true;
                }
                if (member.rows == 4 && member.cols == 4 && member.scalarType == ShaderScalarType::FLOAT && member.arrayStride == 64 &&
                    member.matrixLayout == ShaderMatrixLayout::COLUMN_MAJOR) {
                    out = {"::sky::Matrix4", 64u * member.arrayCount, 16, member.arrayCount};
                    return true;
                }
                return Fail(error, "Unsupported uniform array member '" + member.name +
                                       "' (only bounded float4[N] and column-major float4x4[N] arrays are permitted)");

            default:
                return Fail(error, "Unsupported nested or opaque member '" + member.name + "'");
            }
        }

        const char *ResourceTypeCppName(ShaderResourceType type)
        {
            switch (type) {
            case ShaderResourceType::SAMPLER: return "SAMPLER";
            case ShaderResourceType::SAMPLED_IMAGE: return "SAMPLED_IMAGE";
            case ShaderResourceType::STORAGE_IMAGE: return "STORAGE_IMAGE";
            case ShaderResourceType::UNIFORM_BUFFER: return "UNIFORM_BUFFER";
            case ShaderResourceType::STORAGE_BUFFER: return "STORAGE_BUFFER";
            case ShaderResourceType::INPUT_ATTACHMENT: return "INPUT_ATTACHMENT";
            case ShaderResourceType::UNIFORM_BUFFER_DYNAMIC: return "UNIFORM_BUFFER_DYNAMIC";
            case ShaderResourceType::STORAGE_BUFFER_DYNAMIC: return "STORAGE_BUFFER_DYNAMIC";
            default: return nullptr;
            }
        }

        std::string Hex64Literal(uint64_t value)
        {
            char buf[24]{};
            std::snprintf(buf, sizeof(buf), "0x%016llxull", static_cast<unsigned long long>(value));
            return std::string(buf);
        }

        uint32_t AlignUp(uint32_t value, uint32_t alignment)
        {
            return (value + alignment - 1u) & ~(alignment - 1u);
        }

        bool EmitStruct(const ShaderBlockLayout &block, std::ostringstream &out, std::string &error)
        {
            if (!IsValidIdentifier(block.structName)) {
                return Fail(error, "Uniform block '" + block.name + "' requires a named C++-compatible struct type");
            }
            std::vector<ShaderBlockMember> members = block.members;
            std::ranges::sort(members, [](const ShaderBlockMember &a, const ShaderBlockMember &b) {
                return a.offset != b.offset ? a.offset < b.offset : a.name < b.name;
            });

            std::vector<CppFieldDesc> fieldDescs;
            fieldDescs.reserve(members.size());
            uint32_t maxAlign = 4;
            for (const auto &member : members) {
                if (!IsValidIdentifier(member.name)) {
                    return Fail(error, "Uniform struct '" + block.structName + "' member '" + member.name + "' is not a valid C++ identifier");
                }
                CppFieldDesc desc;
                if (!MapMemberToPortableCpp(member, desc, error)) {
                    return false;
                }
                maxAlign = std::max(maxAlign, desc.alignment);
                fieldDescs.push_back(std::move(desc));
            }

            out << "    struct alignas(" << maxAlign << ") " << block.structName << " {\n";
            uint32_t cursor   = 0;
            uint32_t padIndex = 0;
            for (size_t i = 0; i < members.size(); ++i) {
                const auto &member  = members[i];
                const auto &desc    = fieldDescs[i];
                if (member.offset % desc.alignment != 0) {
                    return Fail(error, "Uniform struct '" + block.structName + "' member '" + member.name +
                                           "' offset is not aligned to portable C++ alignment");
                }
                const auto aligned = AlignUp(cursor, desc.alignment);
                if (member.offset < aligned) {
                    return Fail(error, "Uniform struct '" + block.structName + "' member '" + member.name +
                                           "' offset conflicts with portable C++ alignment");
                }
                if (member.offset > aligned) {
                    const uint32_t gap = member.offset - aligned;
                    if (gap % 4 != 0) {
                        return Fail(error, "Uniform struct '" + block.structName + "' has non-4-byte padding gap before '" + member.name + "'");
                    }
                    out << "        uint32_t _pad" << padIndex++ << "[" << (gap / 4u) << "]{};\n";
                }
                out << "        alignas(" << desc.alignment << ") " << desc.cppType << " " << member.name;
                if (desc.arrayCount > 0) {
                    out << "[" << desc.arrayCount << "]";
                }
                out << "{};\n";
                cursor = member.offset + desc.size;
            }

            uint32_t expectedSize = AlignUp(cursor, maxAlign);
            if (block.size > expectedSize) {
                const uint32_t tailGap = block.size - cursor;
                if (tailGap % 4 != 0) {
                    return Fail(error, "Uniform struct '" + block.structName + "' has non-4-byte trailing extent");
                }
                out << "        uint32_t _tailPad[" << (tailGap / 4u) << "]{};\n";
                expectedSize = AlignUp(block.size, maxAlign);
            }
            out << "    };\n";
            out << "    static_assert(std::is_standard_layout_v<" << block.structName << ">);\n";
            out << "    static_assert(sizeof(" << block.structName << ") == " << expectedSize << "u);\n";
            out << "    static_assert(sizeof(" << block.structName << ") >= " << block.size << "u);\n";
            for (const auto &member : members) {
                out << "    static_assert(offsetof(" << block.structName << ", " << member.name << ") == " << member.offset << "u);\n";
            }
            out << "\n";
            return true;
        }
    } // namespace

    bool GenerateShaderMetaHeader(const ShaderMetaGenRequest &request, ShaderMetaGenResult &out)
    {
        out = {};
        if (request.source.empty()) {
            return Fail(out.error, "ShaderMetaGen requires non-empty Slang source");
        }
        if (!IsValidNamespace(request.namespaceName)) {
            return Fail(out.error, "Invalid C++ namespace: " + request.namespaceName);
        }
        if (!IsValidIdentifier(request.passName)) {
            return Fail(out.error, "Invalid C++ pass identifier: " + request.passName);
        }
        if (!InitSlangGlobalSession()) {
            return Fail(out.error, "createGlobalSession failed");
        }

        ShaderCompileDesc desc;
        desc.source     = request.source;
        desc.sourcePath = request.sourcePath.empty() ? std::string("meta.slang") : request.sourcePath;
        desc.target     = ShaderTarget::SPIRV;
        desc.stage      = ShaderStageFlagBit::VS;
        desc.fileSystem = request.fileSystem;

        ShaderTargetEnvironment environment = DefaultShaderEnvironment(ShaderTarget::SPIRV);
        environment.matrixLayout            = ShaderMatrixLayout::COLUMN_MAJOR;

        const auto sourceSnapshot =
            desc.fileSystem != nullptr && desc.fileSystem->IsBundlePath(desc.sourcePath) ? desc.fileSystem->Snapshot(desc.sourcePath) : nullptr;
        ShaderFileSystem        *activeFiles = desc.fileSystem != nullptr ? (sourceSnapshot ? sourceSnapshot.get() : desc.fileSystem) : nullptr;
        std::vector<std::string> includePaths;
        if (activeFiles != nullptr) {
            includePaths = activeFiles->IncludeRoots();
        }

        ScopedSlangWorkerSession    worker;
        Slang::ComPtr<slang::IBlob> diagnostics;
        AcquiredSlangModule         acquired;
        if (!worker.Get().AcquireModule(desc, environment, {}, 0, activeFiles, includePaths, acquired, diagnostics, out.error)) {
            if (out.error.empty() && diagnostics != nullptr) {
                out.error = static_cast<const char *>(diagnostics->getBufferPointer());
            }
            return false;
        }

        std::vector<std::string> postObservedDeps;
        std::vector<std::string> postMissingDeps;
        ScopedFileBinding        postGuard(acquired.fileBinding, activeFiles, &postObservedDeps, &postMissingDeps);

        Slang::ComPtr<slang::IComponentType> linked;
        if (SLANG_FAILED(acquired.module->link(linked.writeRef(), diagnostics.writeRef()))) {
            out.error = diagnostics ? static_cast<const char *>(diagnostics->getBufferPointer()) : "Slang module link failed";
            return false;
        }
        auto *layout = linked->getLayout(0, diagnostics.writeRef());
        if (!layout) {
            out.error = diagnostics ? static_cast<const char *>(diagnostics->getBufferPointer()) : "Slang program layout is unavailable";
            return false;
        }

        ShaderReflection reflection;
        if (!CollectSlangResources(layout, reflection, ShaderTarget::SPIRV, ShaderStageFlagBit::VS, nullptr, out.error, false, {}, {}, false)) {
            return false;
        }

        // Canonical sort for deterministic output and fingerprint stability.
        std::ranges::sort(reflection.declarations, [](const ShaderResource &a, const ShaderResource &b) {
            if (a.set != b.set)
                return a.set < b.set;
            if (a.binding != b.binding)
                return a.binding < b.binding;
            return a.name < b.name;
        });
        std::ranges::sort(reflection.declaredBlocks, [](const ShaderBlockLayout &a, const ShaderBlockLayout &b) {
            if (a.set != b.set)
                return a.set < b.set;
            if (a.binding != b.binding)
                return a.binding < b.binding;
            return a.name < b.name;
        });

        std::map<std::string, const ShaderBlockLayout *> emittedStructs;
        std::vector<const ShaderBlockLayout *>           orderedStructs;
        std::map<std::pair<uint32_t, uint32_t>, std::string> uniformStructBySlot;
        for (const auto &block : reflection.declaredBlocks) {
            uniformStructBySlot[{block.set, block.binding}] = block.structName;
            const auto it = emittedStructs.find(block.structName);
            if (it == emittedStructs.end()) {
                emittedStructs.emplace(block.structName, &block);
                orderedStructs.push_back(&block);
            } else if (it->second->size != block.size || it->second->members != block.members) {
                return Fail(out.error, "Conflicting uniform struct layouts share name '" + block.structName + "'");
            }
        }

        for (const auto &res : reflection.declarations) {
            if (!IsValidIdentifier(res.name)) {
                return Fail(out.error, "Shader resource '" + res.name + "' is not a valid C++ identifier");
            }
            if (ResourceTypeCppName(res.type) == nullptr) {
                return Fail(out.error, "Unsupported shader resource type for '" + res.name + "'");
            }
        }

        const uint64_t layoutFp = ShaderInterfaceFingerprint(reflection);

        std::ostringstream oss;
        oss << "// Auto-generated by ShaderMetaTool from " << desc.sourcePath << ". Do not edit manually.\n";
        oss << "#pragma once\n\n";
        oss << "#include <aurora/rhi/ShaderParameters.h>\n";
        oss << "#include <aurora/rhi/ShaderReflection.h>\n";
        oss << "#include <core/math/Matrix4.h>\n";
        oss << "#include <core/math/Vector2.h>\n";
        oss << "#include <core/math/Vector4.h>\n\n";
        oss << "#include <array>\n";
        oss << "#include <cstddef>\n";
        oss << "#include <cstdint>\n";
        oss << "#include <type_traits>\n\n";
        oss << "namespace " << request.namespaceName << " {\n\n";

        for (const auto *block : orderedStructs) {
            if (!EmitStruct(*block, oss, out.error)) {
                return false;
            }
        }

        oss << "    struct " << request.passName << "Bindings {\n";
        oss << "        static constexpr uint64_t kLayoutFingerprint = " << Hex64Literal(layoutFp) << ";\n";
        for (const auto &res : reflection.declarations) {
            if (res.type == ShaderResourceType::UNIFORM_BUFFER && !res.descriptorArray) {
                const auto structIt = uniformStructBySlot.find({res.set, res.binding});
                if (structIt == uniformStructBySlot.end() || structIt->second.empty()) {
                    return Fail(out.error, "Uniform buffer '" + res.name + "' is missing reflected struct layout");
                }
                oss << "        static constexpr ::sky::aurora::ShaderUniformSlot<" << structIt->second << "> " << res.name << "{{" << res.set
                    << "u, " << res.binding << "u}};\n";
            } else {
                oss << "        static constexpr ::sky::aurora::ShaderResourceSlot<::sky::aurora::ShaderResourceType::"
                    << ResourceTypeCppName(res.type) << "> " << res.name << "{" << res.set << "u, " << res.binding << "u};\n";
            }
        }
        oss << "    };\n\n";
        oss << "} // namespace " << request.namespaceName << "\n";

        out.header            = oss.str();
        out.layoutFingerprint = layoutFp;
        out.reflection        = std::move(reflection);
        return true;
    }

} // namespace sky::aurora
