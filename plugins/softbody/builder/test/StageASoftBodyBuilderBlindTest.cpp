//
// Blind specification tests for Stage A SoftBodyBuilder DDC coherence contracts:
// - SoftBodyBuilder::IsPlatformDependent() returns true
// - SoftBodyBuilder::AppendExtraCookKeyBytes folds target's merged "mesh" cook domain
// - Distinct mesh.defaultMaterial -> distinct bytes & CookKeys; identical mesh domain -> identical bytes
// - Unknown/missing target fails closed (returns false)
//

#include <core/util/Uuid.h>
#include <framework/asset/AssetBuilder.h>
#include <framework/asset/AssetDdc.h>
#include <framework/asset/CookConfig.h>
#include <framework/serialization/Any.h>
#include <softbody/builder/SoftBodyBuilder.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

using namespace sky;
using namespace sky::softbody;

namespace {

    constexpr const char *kCookTargetsJsonc = R"({
        "targets": {
            "common": {
                "abstract": true,
                "mesh": {
                    "defaultMaterial": "00000000-0000-0000-0000-000000000001"
                }
            },
            "target_a": {
                "extends": "common",
                "mesh": {
                    "defaultMaterial": "11111111-1111-1111-1111-111111111111"
                },
                "image": {
                    "encode": "BC7"
                }
            },
            "target_b": {
                "extends": "common",
                "mesh": {
                    "defaultMaterial": "22222222-2222-2222-2222-222222222222"
                },
                "image": {
                    "encode": "BC7"
                }
            },
            "target_a_same_mesh": {
                "extends": "common",
                "mesh": {
                    "defaultMaterial": "11111111-1111-1111-1111-111111111111"
                },
                "image": {
                    "encode": "ASTC"
                }
            },
            "target_inherits_a": {
                "extends": "target_a"
            },
            "target_overrides_a": {
                "extends": "target_a",
                "mesh": {
                    "defaultMaterial": "33333333-3333-3333-3333-333333333333"
                }
            },
            "target_no_mesh": {
                "image": {
                    "encode": "NONE"
                }
            }
        }
    })";

    CookKeyInput MakeSoftBodyCookKeyInput(const AssetBuilder &builder, const CookConfig &cfg, const std::string &target, const Uuid &sourceUuid)
    {
        CookKeyInput keyInput;
        keyInput.sourceUuid          = sourceUuid;
        keyInput.builderId           = std::string(builder.QueryType(".softbodyrig"));
        keyInput.builderVersion      = builder.GetVersionForSettings(Any{});
        keyInput.isPlatformDependent = builder.IsPlatformDependent();
        keyInput.target              = target;
        keyInput.sourceSha256        = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        EXPECT_TRUE(builder.AppendExtraCookKeyBytes(cfg, target, Any{}, keyInput.canonicalSettingsBytes));
        return keyInput;
    }

} // namespace

TEST(StageASoftBodyBuilderBlindTest, IsPlatformDependentReturnsTrueThroughDerivedAndBaseInterfaces)
{
    SoftBodyBuilder     builder;
    const AssetBuilder &base = builder;

    EXPECT_TRUE(builder.IsPlatformDependent());
    EXPECT_TRUE(base.IsPlatformDependent());
}

TEST(StageASoftBodyBuilderBlindTest, AppendExtraCookKeyBytesDifferentiatesMeshDomainAndPreservesInheritance)
{
    CookConfig  cfg;
    std::string err;
    ASSERT_TRUE(cfg.Parse(kCookTargetsJsonc, &err)) << err;

    SoftBodyBuilder     builder;
    const AssetBuilder &base = builder;

    std::vector<uint8_t> bytesA;
    std::vector<uint8_t> bytesB;
    std::vector<uint8_t> bytesASameMesh;
    std::vector<uint8_t> bytesInheritsA;
    std::vector<uint8_t> bytesOverridesA;
    std::vector<uint8_t> bytesNoMesh;

    ASSERT_TRUE(base.AppendExtraCookKeyBytes(cfg, "target_a", Any{}, bytesA));
    ASSERT_TRUE(base.AppendExtraCookKeyBytes(cfg, "target_b", Any{}, bytesB));
    ASSERT_TRUE(base.AppendExtraCookKeyBytes(cfg, "target_a_same_mesh", Any{}, bytesASameMesh));
    ASSERT_TRUE(base.AppendExtraCookKeyBytes(cfg, "target_inherits_a", Any{}, bytesInheritsA));
    ASSERT_TRUE(base.AppendExtraCookKeyBytes(cfg, "target_overrides_a", Any{}, bytesOverridesA));
    ASSERT_TRUE(base.AppendExtraCookKeyBytes(cfg, "target_no_mesh", Any{}, bytesNoMesh));

    EXPECT_FALSE(bytesA.empty());
    EXPECT_FALSE(bytesB.empty());

    // Different mesh.defaultMaterial values must produce distinct extra cook-key bytes.
    EXPECT_NE(bytesA, bytesB);
    EXPECT_NE(bytesA, bytesOverridesA);
    EXPECT_NE(bytesB, bytesOverridesA);
    EXPECT_NE(bytesA, bytesNoMesh);

    // Identical merged mesh domains produce identical bytes even when unrelated domains (image) differ.
    EXPECT_EQ(bytesA, bytesASameMesh);
    EXPECT_EQ(bytesA, bytesInheritsA);

    // Determinism: repeated calls produce identical byte sequences.
    std::vector<uint8_t> bytesARepeat;
    ASSERT_TRUE(base.AppendExtraCookKeyBytes(cfg, "target_a", Any{}, bytesARepeat));
    EXPECT_EQ(bytesA, bytesARepeat);

    // Append-only contract: pre-existing prefix bytes in `out` must be preserved verbatim.
    std::vector<uint8_t> prefixed = {0xDEu, 0xADu, 0xBEu, 0xEFu};
    ASSERT_TRUE(base.AppendExtraCookKeyBytes(cfg, "target_a", Any{}, prefixed));
    ASSERT_EQ(prefixed.size(), 4u + bytesA.size());
    EXPECT_EQ(prefixed[0], 0xDEu);
    EXPECT_EQ(prefixed[1], 0xADu);
    EXPECT_EQ(prefixed[2], 0xBEu);
    EXPECT_EQ(prefixed[3], 0xEFu);
    EXPECT_TRUE(std::equal(bytesA.begin(), bytesA.end(), prefixed.begin() + 4));
}

TEST(StageASoftBodyBuilderBlindTest, AppendExtraCookKeyBytesFailsClosedOnUnknownOrEmptyTarget)
{
    CookConfig  cfg;
    std::string err;
    ASSERT_TRUE(cfg.Parse(kCookTargetsJsonc, &err)) << err;

    SoftBodyBuilder     builder;
    const AssetBuilder &base = builder;

    std::vector<uint8_t> out;
    EXPECT_FALSE(base.AppendExtraCookKeyBytes(cfg, "unknown_target", Any{}, out));

    std::vector<uint8_t> emptyTargetOut;
    EXPECT_FALSE(base.AppendExtraCookKeyBytes(cfg, "", Any{}, emptyTargetOut));

    CookConfig           emptyCfg;
    std::vector<uint8_t> emptyCfgOut;
    EXPECT_FALSE(base.AppendExtraCookKeyBytes(emptyCfg, "windows", Any{}, emptyCfgOut));
}

TEST(StageASoftBodyBuilderBlindTest, CookKeyChangesAcrossTargetsAndPerTargetDefaultMaterialEdits)
{
    CookConfig  cfgV1;
    CookConfig  cfgV2;
    std::string err;
    ASSERT_TRUE(cfgV1.Parse(R"({
        "targets": {
            "windows": {
                "mesh": { "defaultMaterial": "aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa" }
            },
            "android": {
                "mesh": { "defaultMaterial": "bbbbbbbb-bbbb-bbbb-bbbb-bbbbbbbbbbbb" }
            }
        }
    })",
                            &err))
        << err;
    ASSERT_TRUE(cfgV2.Parse(R"({
        "targets": {
            "windows": {
                "mesh": { "defaultMaterial": "cccccccc-cccc-cccc-cccc-cccccccccccc" }
            },
            "android": {
                "mesh": { "defaultMaterial": "bbbbbbbb-bbbb-bbbb-bbbb-bbbbbbbbbbbb" }
            }
        }
    })",
                            &err))
        << err;

    SoftBodyBuilder builder;
    const Uuid      sourceUuid = Uuid::CreateWithSeed(4041u);

    const std::string keyWinV1 = AssetDdc::ComputeCookKey(MakeSoftBodyCookKeyInput(builder, cfgV1, "windows", sourceUuid));
    const std::string keyAndV1 = AssetDdc::ComputeCookKey(MakeSoftBodyCookKeyInput(builder, cfgV1, "android", sourceUuid));
    const std::string keyWinV2 = AssetDdc::ComputeCookKey(MakeSoftBodyCookKeyInput(builder, cfgV2, "windows", sourceUuid));
    const std::string keyAndV2 = AssetDdc::ComputeCookKey(MakeSoftBodyCookKeyInput(builder, cfgV2, "android", sourceUuid));

    EXPECT_NE(keyWinV1, keyAndV1);
    EXPECT_NE(keyWinV1, keyWinV2);
    EXPECT_EQ(keyAndV1, keyAndV2);
}
