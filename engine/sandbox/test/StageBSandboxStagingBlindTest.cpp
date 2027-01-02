//
// Blind specification tests for Stage B SandboxModule::StageProjectShaderBundle:
// - Pure in-process C++ shader source staging with broken/nonexistent SKY_PYTHON
// - Canonical LF-normalized output and readable returned bundle FileSystemPtr
// - Stale file retirement and unrelated file preservation
// - Fail-closed diagnostics preserving prior valid staged output on invalid resourceModules or missing engine root
//

#include <core/file/FileSystem.h>
#include <core/util/Uuid.h>
#include <editor/sandbox/SandboxModule.h>
#include <framework/platform/PlatformBase.h>
#include <framework/project/ProjectDescriptor.h>

#include <gtest/gtest.h>
#include <rapidjson/document.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

    namespace fs = std::filesystem;
    using sky::editor::SandboxModule;

    void SetEnvVar(const char *name, const char *value)
    {
#if defined(_WIN32)
        _putenv_s(name, value == nullptr ? "" : value);
#else
        if (value != nullptr) {
            setenv(name, value, 1);
        } else {
            unsetenv(name);
        }
#endif
    }

    class ScopedEnvVar {
    public:
        ScopedEnvVar(const char *key, const char *value) : name(key)
        {
            const char *existing = std::getenv(key);
            if (existing != nullptr) {
                hadPrevious = true;
                previous    = existing;
            }
            SetEnvVar(key, value);
        }

        ~ScopedEnvVar()
        {
            SetEnvVar(name.c_str(), hadPrevious ? previous.c_str() : nullptr);
        }

        ScopedEnvVar(const ScopedEnvVar &)            = delete;
        ScopedEnvVar &operator=(const ScopedEnvVar &) = delete;

    private:
        std::string name;
        std::string previous;
        bool        hadPrevious = false;
    };

    class ScopedTempDir {
    public:
        explicit ScopedTempDir(std::string_view prefix)
        {
            std::error_code ec;
            root = fs::temp_directory_path(ec) / (std::string(prefix) + "-" + sky::Uuid::Create().ToString());
            EXPECT_FALSE(ec);
            fs::create_directories(sky::ToNativeFsPath(root), ec);
            EXPECT_FALSE(ec);
        }

        ~ScopedTempDir()
        {
            if (root.empty()) {
                return;
            }
            std::error_code ec;
            fs::remove_all(sky::ToNativeFsPath(root), ec);
        }

        ScopedTempDir(const ScopedTempDir &)            = delete;
        ScopedTempDir &operator=(const ScopedTempDir &) = delete;

        fs::path root;
    };

    bool WriteTextFile(const fs::path &path, std::string_view text)
    {
        std::error_code ec;
        if (!path.parent_path().empty()) {
            fs::create_directories(sky::ToNativeFsPath(path.parent_path()), ec);
            if (ec) {
                return false;
            }
        }
        std::ofstream out(sky::ToNativeFsPath(path), std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return false;
        }
        if (!text.empty()) {
            out.write(text.data(), static_cast<std::streamsize>(text.size()));
        }
        return static_cast<bool>(out);
    }

    bool ReadTextFile(const fs::path &path, std::string &out)
    {
        std::ifstream in(sky::ToNativeFsPath(path), std::ios::binary | std::ios::ate);
        if (!in.is_open()) {
            return false;
        }
        const auto size = in.tellg();
        if (size < 0) {
            return false;
        }
        out.resize(static_cast<size_t>(size));
        in.seekg(0, std::ios::beg);
        if (!out.empty()) {
            in.read(out.data(), static_cast<std::streamsize>(out.size()));
        }
        return static_cast<bool>(in);
    }

    void CreateSyntheticMiniEngine(const fs::path &engineRoot)
    {
        ASSERT_TRUE(WriteTextFile(
            engineRoot / "engine/aurora/resources.json",
            R"({
                "resources": {
                    "owner": "aurora",
                    "roots": [
                        {
                            "kind": "shader",
                            "path": "assets/shaders",
                            "dependencies": [],
                            "includeRoots": [],
                            "exports": []
                        }
                    ]
                }
            })"));
        ASSERT_TRUE(WriteTextFile(
            engineRoot / "engine/aurora/assets/shaders/aurora/Core.slang",
            "// aurora core\r\nfloat4 CoreShade() { return float4(1.0); }\r\n"));
    }

} // namespace

TEST(StageBSandboxStagingBlindTest, StagesProjectResourceModulesInProcessWithoutPython)
{
    const ScopedTempDir tmp("stageb_sandbox_stage_ok");
    const fs::path      engineDir  = tmp.root / "mini_engine";
    const fs::path      projectDir = tmp.root / "my_project";
    CreateSyntheticMiniEngine(engineDir);

    // Project resource module "game" depending on "aurora", plus a second module "extra" later retired.
    ASSERT_TRUE(WriteTextFile(
        projectDir / "shaders_mod/resources.json",
        R"({
            "resources": {
                "owner": "game",
                "roots": [
                    {
                        "kind": "shader",
                        "path": "assets/shaders",
                        "dependencies": ["aurora"],
                        "includeRoots": ["game/include"],
                        "exports": []
                    }
                ]
            }
        })"));
    ASSERT_TRUE(WriteTextFile(
        projectDir / "shaders_mod/assets/shaders/game/Toon.slang",
        "#include \"Util.slangh\"\r\nvoid main() {}\r\n"));
    ASSERT_TRUE(WriteTextFile(
        projectDir / "shaders_mod/assets/shaders/game/include/Util.slangh",
        "#pragma once\r\nfloat ToonStep(float x) { return x; }\r\n"));

    ASSERT_TRUE(WriteTextFile(
        projectDir / "extra_mod/resources.json",
        R"({
            "resources": {
                "owner": "extra",
                "roots": [
                    {
                        "kind": "shader",
                        "path": "assets/shaders",
                        "dependencies": ["aurora"],
                        "includeRoots": [],
                        "exports": []
                    }
                ]
            }
        })"));
    ASSERT_TRUE(WriteTextFile(
        projectDir / "extra_mod/assets/shaders/extra/Glow.slang",
        "// glow\r\n"));

    sky::ProjectDescriptor project;
    project.name            = "StageBEditorDemo";
    project.filePath        = (projectDir / "StageBEditorDemo.skyproj").string();
    project.resourceModules = {"shaders_mod/resources.json", "extra_mod/resources.json"};
    ASSERT_TRUE(project.Write(project.filePath));

    const ScopedEnvVar brokenPython("SKY_PYTHON", "__nonexistent_python_stage_b__");
    const ScopedEnvVar engineRootEnv("SKY_ENGINE_ROOT", engineDir.string().c_str());

    sky::FileSystemPtr bundle;
    std::string        error;
    ASSERT_TRUE(SandboxModule::StageProjectShaderBundle(project, bundle, error)) << error;
    EXPECT_TRUE(error.empty());
    ASSERT_NE(bundle, nullptr);

    const fs::path stagedRoot = projectDir / "Intermediate/editor-shaders/assets/shaders";
    ASSERT_TRUE(fs::exists(sky::ToNativeFsPath(stagedRoot / "shader-sources.json")));

    // Verify staged files on disk are LF-normalized.
    std::string toonDisk;
    ASSERT_TRUE(ReadTextFile(stagedRoot / "game/Toon.slang", toonDisk));
    EXPECT_EQ(toonDisk, "#include \"Util.slangh\"\nvoid main() {}\n");

    std::string coreDisk;
    ASSERT_TRUE(ReadTextFile(stagedRoot / "aurora/Core.slang", coreDisk));
    EXPECT_EQ(coreDisk, "// aurora core\nfloat4 CoreShade() { return float4(1.0); }\n");

    // Verify manifest JSON structure.
    std::string manifestText;
    ASSERT_TRUE(ReadTextFile(stagedRoot / "shader-sources.json", manifestText));
    rapidjson::Document doc;
    doc.Parse(manifestText.c_str(), manifestText.size());
    ASSERT_FALSE(doc.HasParseError());
    ASSERT_TRUE(doc.IsObject());
    EXPECT_EQ(doc["version"].GetInt(), 1);
    ASSERT_TRUE(doc["modules"].IsArray());
    ASSERT_EQ(doc["modules"].Size(), 3u);
    EXPECT_STREQ(doc["modules"][0]["owner"].GetString(), "aurora");
    EXPECT_STREQ(doc["modules"][1]["owner"].GetString(), "extra");
    EXPECT_STREQ(doc["modules"][2]["owner"].GetString(), "game");

    // Verify returned bundle FileSystemPtr reads the staged shader tree directly.
    EXPECT_TRUE(bundle->FileExist(sky::FilePath("assets/shaders/shader-sources.json")));
    EXPECT_TRUE(bundle->FileExist(sky::FilePath("assets/shaders/game/Toon.slang")));
    EXPECT_TRUE(bundle->FileExist(sky::FilePath("assets/shaders/aurora/Core.slang")));
    auto toonFile = bundle->OpenFile(sky::FilePath("assets/shaders/game/Toon.slang"));
    ASSERT_NE(toonFile, nullptr);
    std::string toonFromBundle;
    ASSERT_TRUE(toonFile->ReadString(toonFromBundle));
    EXPECT_EQ(toonFromBundle, toonDisk);

    // Plant an unrelated file and remove "extra": re-staging must retire extra/Glow.slang and preserve unrelated.txt.
    ASSERT_TRUE(WriteTextFile(stagedRoot / "unrelated.txt", "keep-editor-note"));
    project.resourceModules = {"shaders_mod/resources.json"};
    sky::FileSystemPtr bundleAfter;
    error.clear();
    ASSERT_TRUE(SandboxModule::StageProjectShaderBundle(project, bundleAfter, error)) << error;
    ASSERT_NE(bundleAfter, nullptr);
    EXPECT_FALSE(fs::exists(sky::ToNativeFsPath(stagedRoot / "extra/Glow.slang")));
    EXPECT_TRUE(fs::exists(sky::ToNativeFsPath(stagedRoot / "game/Toon.slang")));
    std::string unrelated;
    ASSERT_TRUE(ReadTextFile(stagedRoot / "unrelated.txt", unrelated));
    EXPECT_EQ(unrelated, "keep-editor-note");
}

TEST(StageBSandboxStagingBlindTest, InvalidResourceModulesFailClosedAndPreservePriorOutput)
{
    const ScopedTempDir tmp("stageb_sandbox_stage_invalid");
    const fs::path      engineDir  = tmp.root / "mini_engine";
    const fs::path      projectDir = tmp.root / "my_project";
    CreateSyntheticMiniEngine(engineDir);

    ASSERT_TRUE(WriteTextFile(
        projectDir / "good/resources.json",
        R"({"resources":{"owner":"good","roots":[{"kind":"shader","path":"assets/shaders","dependencies":["aurora"]}]}})"));
    ASSERT_TRUE(WriteTextFile(projectDir / "good/assets/shaders/good/Ok.slang", "// ok\n"));

    // Prepare invalid project modules to test fail-closed behavior.
    ASSERT_TRUE(WriteTextFile(
        projectDir / "bad_dep/resources.json",
        R"({"resources":{"owner":"bad_dep","roots":[{"kind":"shader","path":"assets/shaders","dependencies":["missing_owner"]}]}})"));
    ASSERT_TRUE(WriteTextFile(projectDir / "bad_dep/assets/shaders/bad_dep/Bad.slang", "// bad\n"));

    ASSERT_TRUE(WriteTextFile(
        projectDir / "bad_hdr/resources.json",
        R"({"resources":{"owner":"bad_hdr","roots":[{"kind":"shader","path":"assets/shaders"}]}})"));
    ASSERT_TRUE(WriteTextFile(projectDir / "bad_hdr/assets/shaders/bad_hdr/Illegal.h", "struct S {};\n"));

    ASSERT_TRUE(WriteTextFile(
        tmp.root / "outside/resources.json",
        R"({"resources":{"owner":"out","roots":[{"kind":"shader","path":"assets/shaders"}]}})"));
    ASSERT_TRUE(WriteTextFile(tmp.root / "outside/assets/shaders/out/Out.slang", "// out\n"));

    const ScopedEnvVar brokenPython("SKY_PYTHON", "__nonexistent_python_stage_b__");
    const ScopedEnvVar engineRootEnv("SKY_ENGINE_ROOT", engineDir.string().c_str());

    sky::ProjectDescriptor project;
    project.name            = "FailClosedDemo";
    project.filePath        = (projectDir / "FailClosedDemo.skyproj").string();
    project.resourceModules = {"good/resources.json"};

    sky::FileSystemPtr initialBundle;
    std::string        error;
    ASSERT_TRUE(SandboxModule::StageProjectShaderBundle(project, initialBundle, error)) << error;
    ASSERT_NE(initialBundle, nullptr);

    const fs::path stagedRoot = projectDir / "Intermediate/editor-shaders/assets/shaders";
    std::string    manifestBefore;
    std::string    okBefore;
    ASSERT_TRUE(ReadTextFile(stagedRoot / "shader-sources.json", manifestBefore));
    ASSERT_TRUE(ReadTextFile(stagedRoot / "good/Ok.slang", okBefore));

    const std::vector<std::vector<std::string>> badModuleSets = {
        {"missing/resources.json"},
        {"../outside/resources.json"},
        {"good/resources.json", "bad_dep/resources.json"},
        {"good/resources.json", "bad_hdr/resources.json"},
    };

    for (const auto &badModules : badModuleSets) {
        project.resourceModules = badModules;
        sky::FileSystemPtr failedBundle;
        std::string        failError;
        EXPECT_FALSE(SandboxModule::StageProjectShaderBundle(project, failedBundle, failError));
        EXPECT_FALSE(failError.empty());
        EXPECT_EQ(failedBundle, nullptr);

        // Prior valid staged output must remain untouched.
        std::string manifestAfter;
        std::string okAfter;
        ASSERT_TRUE(ReadTextFile(stagedRoot / "shader-sources.json", manifestAfter));
        ASSERT_TRUE(ReadTextFile(stagedRoot / "good/Ok.slang", okAfter));
        EXPECT_EQ(manifestAfter, manifestBefore);
        EXPECT_EQ(okAfter, okBefore);
    }
}

TEST(StageBSandboxStagingBlindTest, MissingEngineRootEmptyProjectAndEngineOnlyFallback)
{
    const ScopedTempDir tmp("stageb_sandbox_stage_roots");
    const fs::path      projectDir = tmp.root / "proj";
    std::error_code     ec;
    fs::create_directories(sky::ToNativeFsPath(projectDir), ec);
    ASSERT_FALSE(ec);

    sky::ProjectDescriptor project;
    project.name     = "Minimal";
    project.filePath = (projectDir / "Minimal.skyproj").string();

    const ScopedEnvVar brokenPython("SKY_PYTHON", "__nonexistent_python_stage_b__");

    // 1. Missing SKY_ENGINE_ROOT directory fails closed when Platform bundle path is uninitialized/empty.
    if (sky::Platform::Get()->GetBundlePath().empty()) {
        const ScopedEnvVar missingEngine("SKY_ENGINE_ROOT", (tmp.root / "no_such_engine").string().c_str());
        sky::FileSystemPtr bundle;
        std::string        error;
        EXPECT_FALSE(SandboxModule::StageProjectShaderBundle(project, bundle, error));
        EXPECT_FALSE(error.empty());
        EXPECT_EQ(bundle, nullptr);

        // Existing empty directory lacking engine/aurora/resources.json also fails closed.
        const fs::path emptyDir = tmp.root / "empty_engine";
        fs::create_directories(sky::ToNativeFsPath(emptyDir), ec);
        ASSERT_FALSE(ec);
        const ScopedEnvVar emptyEngine("SKY_ENGINE_ROOT", emptyDir.string().c_str());
        error.clear();
        EXPECT_FALSE(SandboxModule::StageProjectShaderBundle(project, bundle, error));
        EXPECT_FALSE(error.empty());
        EXPECT_EQ(bundle, nullptr);
    }

    // 2. Valid engine root with empty project filePath fails closed.
    const fs::path engineDir = tmp.root / "mini_engine";
    CreateSyntheticMiniEngine(engineDir);
    const ScopedEnvVar validEngine("SKY_ENGINE_ROOT", engineDir.string().c_str());
    {
        sky::ProjectDescriptor noPathProject;
        noPathProject.name = "NoPath";
        sky::FileSystemPtr bundle;
        std::string        error;
        EXPECT_FALSE(SandboxModule::StageProjectShaderBundle(noPathProject, bundle, error));
        EXPECT_FALSE(error.empty());
        EXPECT_EQ(bundle, nullptr);
    }

    // 3. Valid engine root with empty resourceModules stages engine builtin shaders cleanly in-process.
    {
        sky::FileSystemPtr bundle;
        std::string        error;
        ASSERT_TRUE(SandboxModule::StageProjectShaderBundle(project, bundle, error)) << error;
        EXPECT_TRUE(error.empty());
        ASSERT_NE(bundle, nullptr);
        EXPECT_TRUE(bundle->FileExist(sky::FilePath("assets/shaders/shader-sources.json")));
        EXPECT_TRUE(bundle->FileExist(sky::FilePath("assets/shaders/aurora/Core.slang")));
    }
}
