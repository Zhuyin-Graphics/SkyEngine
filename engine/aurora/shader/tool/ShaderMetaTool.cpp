//
// Offline CLI tool: reflect a Slang shader and emit (or --check) a deterministic C++ metadata header.
//

#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderMetaGen.h>

#include <core/file/FileSystem.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {
    void PrintUsage()
    {
        std::cerr << "usage: ShaderMetaTool [--check] --input <file.slang> --output <file.h> "
                     "--namespace <ns> --pass <PassName> [--include <dir>]...\n";
    }

    bool ReadTextFile(const std::filesystem::path &path, std::string &out)
    {
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs) {
            return false;
        }
        std::ostringstream ss;
        ss << ifs.rdbuf();
        out = ss.str();
        return ifs.good() || ifs.eof();
    }

    bool WriteTextFile(const std::filesystem::path &path, const std::string &content)
    {
        std::error_code ec;
        if (path.has_parent_path()) {
            std::filesystem::create_directories(path.parent_path(), ec);
            if (ec) {
                return false;
            }
        }
        std::filesystem::path temp = path;
        temp += ".tmp";
        std::ofstream ofs(temp, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            return false;
        }
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        ofs.close();
        if (!ofs) {
            std::filesystem::remove(temp, ec);
            return false;
        }
        std::filesystem::rename(temp, path, ec);
        if (ec) {
            std::filesystem::remove(temp, ec);
            return false;
        }
        return true;
    }
} // namespace

int main(int argc, char **argv)
{
    bool                     checkMode = false;
    std::string              inputPath;
    std::string              outputPath;
    std::string              namespaceName;
    std::string              passName;
    std::vector<std::string> includeDirs;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--check") {
            checkMode = true;
        } else if (arg == "--input" && i + 1 < argc) {
            inputPath = argv[++i];
        } else if (arg == "--output" && i + 1 < argc) {
            outputPath = argv[++i];
        } else if (arg == "--namespace" && i + 1 < argc) {
            namespaceName = argv[++i];
        } else if (arg == "--pass" && i + 1 < argc) {
            passName = argv[++i];
        } else if (arg == "--include" && i + 1 < argc) {
            includeDirs.emplace_back(argv[++i]);
        } else {
            PrintUsage();
            return 1;
        }
    }

    if (inputPath.empty() || outputPath.empty() || namespaceName.empty() || passName.empty()) {
        PrintUsage();
        return 1;
    }

    const std::filesystem::path inputFile(inputPath);
    std::string                 source;
    if (!ReadTextFile(inputFile, source)) {
        std::cerr << "ShaderMetaTool: failed to read input file: " << inputPath << "\n";
        return 1;
    }

    ShaderFileSystem shaderFs;
    if (inputFile.has_parent_path()) {
        shaderFs.AddSearchPath(inputFile.parent_path().generic_string());
    }
    for (const auto &dir : includeDirs) {
        shaderFs.AddSearchPath(std::filesystem::path(dir).generic_string());
        NativeFileSystem includeRoot{FilePath(dir)};
        std::string      bundleError;
        (void)shaderFs.LoadBundles(includeRoot, "", &bundleError);
    }

    ShaderMetaGenRequest request;
    request.sourcePath    = inputFile.filename().generic_string();
    request.source        = std::move(source);
    request.namespaceName = namespaceName;
    request.passName      = passName;
    request.fileSystem    = &shaderFs;

    ShaderMetaGenResult generated;
    if (!GenerateShaderMetaHeader(request, generated)) {
        std::cerr << "ShaderMetaTool: generation failed: " << generated.error << "\n";
        return 1;
    }

    const std::filesystem::path outputFile(outputPath);
    std::string                 existing;
    const bool                  exists = ReadTextFile(outputFile, existing);

    if (checkMode) {
        if (!exists || existing != generated.header) {
            std::cerr << "ShaderMetaTool: header is out of date: " << outputPath << "\n";
            return 2;
        }
        return 0;
    }

    if (exists && existing == generated.header) {
        return 0;
    }
    if (!WriteTextFile(outputFile, generated.header)) {
        std::cerr << "ShaderMetaTool: failed to write output file: " << outputPath << "\n";
        return 1;
    }
    return 0;
}
