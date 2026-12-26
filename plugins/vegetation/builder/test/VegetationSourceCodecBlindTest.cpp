//
// Created on 2026/12/24.
//

#include <builder/vegetation/VegetationSource.h>

#include <core/math/Vector3.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <vegetation/VegetationAsset.h>
#include <vegetation/VegetationTypes.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

    namespace veg = sky::vegetation;

    bool FloatNear(float lhs, float rhs)
    {
        const float scale = std::max(1.0f, std::max(std::fabs(lhs), std::fabs(rhs)));
        return std::fabs(lhs - rhs) <= 1e-5f * scale;
    }

    bool Vec3Near(const sky::Vector3 &lhs, const sky::Vector3 &rhs)
    {
        return FloatNear(lhs.x, rhs.x) && FloatNear(lhs.y, rhs.y) && FloatNear(lhs.z, rhs.z);
    }

    bool Vec3Exact(const sky::Vector3 &lhs, const sky::Vector3 &rhs)
    {
        return lhs.x == rhs.x && lhs.y == rhs.y && lhs.z == rhs.z;
    }

    veg::VegetationSourceData MakeRichSourceData()
    {
        veg::VegetationSourceData src;
        src.config.seed                 = 0x12345678u;
        src.config.pointsPerSquareMeter = 2.5f;

        veg::VegetationExclusionBox boxA;
        boxA.min = sky::Vector3(-12.5f, -2.0f, -8.25f);
        boxA.max = sky::Vector3(4.5f, 10.0f, 6.75f);
        veg::VegetationExclusionBox boxB;
        boxB.min = sky::Vector3(100.0f, 0.0f, 50.0f);
        boxB.max = sky::Vector3(120.0f, 15.0f, 70.0f);
        src.config.exclusion.boxes = {boxA, boxB};

        veg::VegetationExclusionCorridor road;
        road.points    = {sky::Vector3(0.0f, 0.0f, 0.0f), sky::Vector3(25.0f, 1.5f, 10.0f), sky::Vector3(50.0f, 2.0f, 40.0f)};
        road.halfWidth = 6.25f;
        src.config.exclusion.corridors = {road};

        veg::VegetationSpecies pine;
        pine.mesh           = sky::Uuid::CreateFromString("C1000001-1111-4000-8000-000000000001");
        pine.density        = 0.75f;
        pine.scaleMin       = 0.75f;
        pine.scaleMax       = 1.5f;
        pine.rotationJitter = 180.0f;
        pine.windResponse   = 0.5f;

        veg::VegetationSpecies fern;
        fern.mesh           = sky::Uuid::CreateFromString("C1000002-2222-4000-8000-000000000002");
        fern.density        = 1.25f;
        fern.scaleMin       = 0.5f;
        fern.scaleMax       = 1.0f;
        fern.rotationJitter = 360.0f;
        fern.windResponse   = 1.25f;

        veg::VegetationBiome forest;
        forest.id             = 1u;
        forest.minSlopeDeg    = 2.5f;
        forest.maxSlopeDeg    = 35.0f;
        forest.minHeight      = -50.0f;
        forest.maxHeight      = 250.0f;
        forest.layerIndex     = 2;
        forest.minLayerWeight = 0.25f;
        forest.density        = 1.5f;
        forest.species        = {pine, fern};

        veg::VegetationBiome meadow;
        meadow.id             = 7u;
        meadow.minSlopeDeg    = 0.0f;
        meadow.maxSlopeDeg    = 20.0f;
        meadow.minHeight      = 0.0f;
        meadow.maxHeight      = 100.0f;
        meadow.layerIndex     = -1;
        meadow.minLayerWeight = 0.5f;
        meadow.density        = 0.875f;
        meadow.species        = {fern};

        src.palette.biomes = {forest, meadow};

        veg::VegetationDensityMap mapA;
        mapA.origin     = sky::Vector3(-64.0f, 0.0f, -32.0f);
        mapA.resolution = 2.0f;
        mapA.sizeX      = 3u;
        mapA.sizeY      = 2u;
        mapA.data       = {0u, 1u, 127u, 128u, 254u, 255u};

        veg::VegetationDensityMap mapEmpty;
        mapEmpty.origin     = sky::Vector3(10.0f, 5.0f, 20.0f);
        mapEmpty.resolution = 4.0f;
        mapEmpty.sizeX      = 0u;
        mapEmpty.sizeY      = 0u;
        mapEmpty.data       = {};

        src.densityMaps = {mapA, mapEmpty};

        veg::VegetationInstance instA;
        instA.position     = sky::Vector3(1.25f, 3.5f, -7.75f);
        instA.rotation     = 90.0f;
        instA.scale        = 1.125f;
        instA.biomeId      = 1u;
        instA.speciesIndex = 0u;

        veg::VegetationInstance instB;
        instB.position     = sky::Vector3(-40.0f, 12.0f, 88.5f);
        instB.rotation     = 270.5f;
        instB.scale        = 0.875f;
        instB.biomeId      = 7u;
        instB.speciesIndex = 0u;

        src.instances = {instA, instB};
        return src;
    }

    veg::VegetationSourceData MakeSentinelSourceData()
    {
        veg::VegetationSourceData sentinel;
        sentinel.config.seed                 = 0xDEADBEEFu;
        sentinel.config.pointsPerSquareMeter = 7.25f;

        veg::VegetationExclusionBox box;
        box.min = sky::Vector3(1.0f, 2.0f, 3.0f);
        box.max = sky::Vector3(4.0f, 5.0f, 6.0f);
        sentinel.config.exclusion.boxes.push_back(box);

        veg::VegetationSpecies sp;
        sp.mesh = sky::Uuid::CreateFromString("D9999999-9999-4000-8000-999999999999");
        veg::VegetationBiome b;
        b.id      = 99u;
        b.species = {sp};
        sentinel.palette.biomes.push_back(b);

        veg::VegetationDensityMap dm;
        dm.origin     = sky::Vector3(9.0f, 8.0f, 7.0f);
        dm.resolution = 3.0f;
        dm.sizeX      = 2u;
        dm.sizeY      = 1u;
        dm.data       = {42u, 200u};
        sentinel.densityMaps.push_back(dm);

        veg::VegetationInstance inst;
        inst.position     = sky::Vector3(5.0f, 6.0f, 7.0f);
        inst.rotation     = 45.0f;
        inst.scale        = 2.0f;
        inst.biomeId      = 99u;
        inst.speciesIndex = 0u;
        sentinel.instances.push_back(inst);
        return sentinel;
    }

    void ExpectSourceDataNearEqual(const veg::VegetationSourceData &actual, const veg::VegetationSourceData &expected)
    {
        EXPECT_EQ(actual.config.seed, expected.config.seed);
        EXPECT_TRUE(FloatNear(actual.config.pointsPerSquareMeter, expected.config.pointsPerSquareMeter));

        ASSERT_EQ(actual.config.exclusion.boxes.size(), expected.config.exclusion.boxes.size());
        for (size_t i = 0; i < expected.config.exclusion.boxes.size(); ++i) {
            EXPECT_TRUE(Vec3Near(actual.config.exclusion.boxes[i].min, expected.config.exclusion.boxes[i].min));
            EXPECT_TRUE(Vec3Near(actual.config.exclusion.boxes[i].max, expected.config.exclusion.boxes[i].max));
        }

        ASSERT_EQ(actual.config.exclusion.corridors.size(), expected.config.exclusion.corridors.size());
        for (size_t i = 0; i < expected.config.exclusion.corridors.size(); ++i) {
            const auto &ac = actual.config.exclusion.corridors[i];
            const auto &ec = expected.config.exclusion.corridors[i];
            EXPECT_TRUE(FloatNear(ac.halfWidth, ec.halfWidth));
            ASSERT_EQ(ac.points.size(), ec.points.size());
            for (size_t p = 0; p < ec.points.size(); ++p) {
                EXPECT_TRUE(Vec3Near(ac.points[p], ec.points[p]));
            }
        }

        ASSERT_EQ(actual.palette.biomes.size(), expected.palette.biomes.size());
        for (size_t i = 0; i < expected.palette.biomes.size(); ++i) {
            const auto &ab = actual.palette.biomes[i];
            const auto &eb = expected.palette.biomes[i];
            EXPECT_EQ(ab.id, eb.id);
            EXPECT_TRUE(FloatNear(ab.minSlopeDeg, eb.minSlopeDeg));
            EXPECT_TRUE(FloatNear(ab.maxSlopeDeg, eb.maxSlopeDeg));
            EXPECT_TRUE(FloatNear(ab.minHeight, eb.minHeight));
            EXPECT_TRUE(FloatNear(ab.maxHeight, eb.maxHeight));
            EXPECT_EQ(ab.layerIndex, eb.layerIndex);
            EXPECT_TRUE(FloatNear(ab.minLayerWeight, eb.minLayerWeight));
            EXPECT_TRUE(FloatNear(ab.density, eb.density));
            ASSERT_EQ(ab.species.size(), eb.species.size());
            for (size_t s = 0; s < eb.species.size(); ++s) {
                const auto &as = ab.species[s];
                const auto &es = eb.species[s];
                EXPECT_EQ(as.mesh, es.mesh);
                EXPECT_TRUE(FloatNear(as.density, es.density));
                EXPECT_TRUE(FloatNear(as.scaleMin, es.scaleMin));
                EXPECT_TRUE(FloatNear(as.scaleMax, es.scaleMax));
                EXPECT_TRUE(FloatNear(as.rotationJitter, es.rotationJitter));
                EXPECT_TRUE(FloatNear(as.windResponse, es.windResponse));
            }
        }

        ASSERT_EQ(actual.densityMaps.size(), expected.densityMaps.size());
        for (size_t i = 0; i < expected.densityMaps.size(); ++i) {
            const auto &am = actual.densityMaps[i];
            const auto &em = expected.densityMaps[i];
            EXPECT_TRUE(Vec3Near(am.origin, em.origin));
            EXPECT_TRUE(FloatNear(am.resolution, em.resolution));
            EXPECT_EQ(am.sizeX, em.sizeX);
            EXPECT_EQ(am.sizeY, em.sizeY);
            EXPECT_EQ(am.data, em.data);
        }

        ASSERT_EQ(actual.instances.size(), expected.instances.size());
        for (size_t i = 0; i < expected.instances.size(); ++i) {
            const auto &ai = actual.instances[i];
            const auto &ei = expected.instances[i];
            EXPECT_TRUE(Vec3Near(ai.position, ei.position));
            EXPECT_TRUE(FloatNear(ai.rotation, ei.rotation));
            EXPECT_TRUE(FloatNear(ai.scale, ei.scale));
            EXPECT_EQ(ai.biomeId, ei.biomeId);
            EXPECT_EQ(ai.speciesIndex, ei.speciesIndex);
        }
    }

    void ExpectSourceDataExactEqual(const veg::VegetationSourceData &actual, const veg::VegetationSourceData &expected)
    {
        EXPECT_EQ(actual.config.seed, expected.config.seed);
        EXPECT_EQ(actual.config.pointsPerSquareMeter, expected.config.pointsPerSquareMeter);
        ASSERT_EQ(actual.config.exclusion.boxes.size(), expected.config.exclusion.boxes.size());
        for (size_t i = 0; i < expected.config.exclusion.boxes.size(); ++i) {
            EXPECT_TRUE(Vec3Exact(actual.config.exclusion.boxes[i].min, expected.config.exclusion.boxes[i].min));
            EXPECT_TRUE(Vec3Exact(actual.config.exclusion.boxes[i].max, expected.config.exclusion.boxes[i].max));
        }
        ASSERT_EQ(actual.palette.biomes.size(), expected.palette.biomes.size());
        for (size_t i = 0; i < expected.palette.biomes.size(); ++i) {
            EXPECT_EQ(actual.palette.biomes[i].id, expected.palette.biomes[i].id);
            ASSERT_EQ(actual.palette.biomes[i].species.size(), expected.palette.biomes[i].species.size());
            for (size_t s = 0; s < expected.palette.biomes[i].species.size(); ++s) {
                EXPECT_EQ(actual.palette.biomes[i].species[s].mesh, expected.palette.biomes[i].species[s].mesh);
            }
        }
        ASSERT_EQ(actual.densityMaps.size(), expected.densityMaps.size());
        for (size_t i = 0; i < expected.densityMaps.size(); ++i) {
            EXPECT_EQ(actual.densityMaps[i].sizeX, expected.densityMaps[i].sizeX);
            EXPECT_EQ(actual.densityMaps[i].sizeY, expected.densityMaps[i].sizeY);
            EXPECT_EQ(actual.densityMaps[i].data, expected.densityMaps[i].data);
        }
        ASSERT_EQ(actual.instances.size(), expected.instances.size());
        for (size_t i = 0; i < expected.instances.size(); ++i) {
            EXPECT_TRUE(Vec3Exact(actual.instances[i].position, expected.instances[i].position));
            EXPECT_EQ(actual.instances[i].biomeId, expected.instances[i].biomeId);
        }
    }

    bool AsciiEqualsIgnoreCase(std::string_view lhs, std::string_view rhs)
    {
        if (lhs.size() != rhs.size()) {
            return false;
        }
        for (size_t i = 0; i < lhs.size(); ++i) {
            const auto toLow = [](unsigned char c) {
                return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
            };
            if (toLow(static_cast<unsigned char>(lhs[i])) != toLow(static_cast<unsigned char>(rhs[i]))) {
                return false;
            }
        }
        return true;
    }

    rapidjson::Value *FindMemberInsensitive(rapidjson::Value &obj, std::string_view key)
    {
        if (!obj.IsObject()) {
            return nullptr;
        }
        for (auto it = obj.MemberBegin(); it != obj.MemberEnd(); ++it) {
            const std::string_view memberName(it->name.GetString(), it->name.GetStringLength());
            if (AsciiEqualsIgnoreCase(memberName, key)) {
                return &it->value;
            }
        }
        // Unwrap nested reflected {"classId": ..., "elements": {...}} objects when looking up member fields.
        if (!AsciiEqualsIgnoreCase(key, "classId") && !AsciiEqualsIgnoreCase(key, "elements")) {
            for (auto it = obj.MemberBegin(); it != obj.MemberEnd(); ++it) {
                const std::string_view memberName(it->name.GetString(), it->name.GetStringLength());
                if (AsciiEqualsIgnoreCase(memberName, "elements") && it->value.IsObject()) {
                    return FindMemberInsensitive(it->value, key);
                }
            }
        }
        return nullptr;
    }

    // Supports both flat objects and {"classId": ..., "data": {...}} archive layouts.
    rapidjson::Value *FindPayloadObject(rapidjson::Document &doc)
    {
        if (!doc.IsObject()) {
            return nullptr;
        }
        if (FindMemberInsensitive(doc, "config") != nullptr) {
            return &doc;
        }
        for (auto it = doc.MemberBegin(); it != doc.MemberEnd(); ++it) {
            if (it->value.IsObject() && FindMemberInsensitive(it->value, "config") != nullptr) {
                return &it->value;
            }
        }
        return nullptr;
    }

    std::string StringifyJson(const rapidjson::Value &val)
    {
        rapidjson::StringBuffer                    buffer;
        rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
        val.Accept(writer);
        return std::string(buffer.GetString(), buffer.GetSize());
    }

    void ExpectParseFailsPreservingSentinel(const std::string &jsonText)
    {
        const auto  sentinel = MakeSentinelSourceData();
        auto        target   = sentinel;
        std::string err;
        EXPECT_FALSE(target.ParseJson(jsonText, err));
        EXPECT_FALSE(err.empty());
        ExpectSourceDataExactEqual(target, sentinel);
    }

    std::string MakeRepeatedEmptyObjectArray(size_t count)
    {
        std::string out;
        out.reserve(count * 3u + 2u);
        out.push_back('[');
        for (size_t i = 0; i < count; ++i) {
            if (i > 0u) {
                out.push_back(',');
            }
            out.append("{}");
        }
        out.push_back(']');
        return out;
    }

} // namespace

TEST(VegetationSourceCodecBlindTest, FullRoundTripAndDefaultEmptyRoundTrip)
{
    const auto        src      = MakeRichSourceData();
    const std::string jsonText = src.ToJson();
    ASSERT_FALSE(jsonText.empty());

    rapidjson::Document doc;
    doc.Parse(jsonText.data(), jsonText.size());
    ASSERT_FALSE(doc.HasParseError());
    ASSERT_TRUE(doc.IsObject());

    // Parsing into a pre-populated target replaces every field cleanly.
    auto        decoded = MakeSentinelSourceData();
    std::string err     = "prior_error";
    ASSERT_TRUE(decoded.ParseJson(jsonText, err)) << err;
    ExpectSourceDataNearEqual(decoded, src);

    // Re-serialization and second parse stay stable.
    const std::string         jsonText2 = decoded.ToJson();
    veg::VegetationSourceData decoded2;
    err.clear();
    ASSERT_TRUE(decoded2.ParseJson(jsonText2, err)) << err;
    ExpectSourceDataNearEqual(decoded2, src);

    // Empty default VegetationSourceData round-trips cleanly and clears prior fields.
    const veg::VegetationSourceData emptySrc;
    const std::string               emptyJson = emptySrc.ToJson();
    ASSERT_FALSE(emptyJson.empty());

    auto emptyDst = MakeSentinelSourceData();
    err.clear();
    ASSERT_TRUE(emptyDst.ParseJson(emptyJson, err)) << err;
    EXPECT_EQ(emptyDst.config.seed, 0u);
    EXPECT_TRUE(FloatNear(emptyDst.config.pointsPerSquareMeter, 1.0f));
    EXPECT_TRUE(emptyDst.config.exclusion.boxes.empty());
    EXPECT_TRUE(emptyDst.config.exclusion.corridors.empty());
    EXPECT_TRUE(emptyDst.palette.biomes.empty());
    EXPECT_TRUE(emptyDst.densityMaps.empty());
    EXPECT_TRUE(emptyDst.instances.empty());
}

TEST(VegetationSourceCodecBlindTest, RejectsInvalidSyntaxRootTypesAndMalformedClassId)
{
    ExpectParseFailsPreservingSentinel("");
    ExpectParseFailsPreservingSentinel("{");
    ExpectParseFailsPreservingSentinel("{\"config\":");
    ExpectParseFailsPreservingSentinel("{} trailing");
    ExpectParseFailsPreservingSentinel("[]");
    ExpectParseFailsPreservingSentinel("null");
    ExpectParseFailsPreservingSentinel("42");
    ExpectParseFailsPreservingSentinel("\"vegetation\"");
    ExpectParseFailsPreservingSentinel("true");

    // Standalone malformed classId payloads.
    ExpectParseFailsPreservingSentinel("{\"classId\":\"not-a-uuid\"}");
    ExpectParseFailsPreservingSentinel("{\"classId\":\"\"}");
    ExpectParseFailsPreservingSentinel("{\"classId\":\"00000000-0000-0000-0000-000000000000\"}");
    ExpectParseFailsPreservingSentinel("{\"classId\":\"11111111-2222-3333-4444-555555555555\"}");
    ExpectParseFailsPreservingSentinel("{\"classId\":12345}");
    ExpectParseFailsPreservingSentinel("{\"classId\":[]}");

    // Mutate classId directly inside a valid serialized document.
    const std::string baseJson = MakeRichSourceData().ToJson();
    const auto mutateClassId = [&](auto &&setter) {
        rapidjson::Document doc;
        doc.Parse(baseJson.data(), baseJson.size());
        ASSERT_FALSE(doc.HasParseError());
        auto *member = FindMemberInsensitive(doc, "classId");
        if (member != nullptr) {
            setter(*member, doc.GetAllocator());
        } else {
            rapidjson::Value badVal;
            setter(badVal, doc.GetAllocator());
            doc.AddMember("classId", badVal, doc.GetAllocator());
        }
        ExpectParseFailsPreservingSentinel(StringifyJson(doc));
    };

    mutateClassId([](rapidjson::Value &v, rapidjson::Document::AllocatorType &a) { v.SetString("bad-uuid", a); });
    mutateClassId([](rapidjson::Value &v, rapidjson::Document::AllocatorType &a) {
        v.SetString("11111111-2222-3333-4444-555555555555", a);
    });
    mutateClassId([](rapidjson::Value &v, rapidjson::Document::AllocatorType &) { v.SetUint(999u); });
    mutateClassId([](rapidjson::Value &v, rapidjson::Document::AllocatorType &) { v.SetNull(); });
}

TEST(VegetationSourceCodecBlindTest, RejectsWrongFieldTypesWithoutClobbering)
{
    const std::string baseJson = MakeRichSourceData().ToJson();

    const auto mutatePayloadAndExpectFail = [&](auto &&mutator) {
        rapidjson::Document doc;
        doc.Parse(baseJson.data(), baseJson.size());
        ASSERT_FALSE(doc.HasParseError());
        auto *payload = FindPayloadObject(doc);
        ASSERT_NE(payload, nullptr);
        mutator(*payload, doc.GetAllocator());
        ExpectParseFailsPreservingSentinel(StringifyJson(doc));
    };

    // Top-level section type mismatches.
    mutatePayloadAndExpectFail([](rapidjson::Value &p, rapidjson::Document::AllocatorType &a) {
        auto *v = FindMemberInsensitive(p, "config");
        ASSERT_NE(v, nullptr);
        v->SetString("bad_config", a);
    });
    mutatePayloadAndExpectFail([](rapidjson::Value &p, rapidjson::Document::AllocatorType &a) {
        auto *v = FindMemberInsensitive(p, "palette");
        ASSERT_NE(v, nullptr);
        v->SetArray();
    });
    mutatePayloadAndExpectFail([](rapidjson::Value &p, rapidjson::Document::AllocatorType &) {
        auto *v = FindMemberInsensitive(p, "densityMaps");
        ASSERT_NE(v, nullptr);
        v->SetObject();
    });
    mutatePayloadAndExpectFail([](rapidjson::Value &p, rapidjson::Document::AllocatorType &) {
        auto *v = FindMemberInsensitive(p, "instances");
        ASSERT_NE(v, nullptr);
        v->SetObject();
    });

    // Config nested scalar/container mismatches.
    mutatePayloadAndExpectFail([](rapidjson::Value &p, rapidjson::Document::AllocatorType &a) {
        auto *cfg  = FindMemberInsensitive(p, "config");
        auto *seed = FindMemberInsensitive(*cfg, "seed");
        ASSERT_NE(seed, nullptr);
        seed->SetString("not_a_uint", a);
    });
    mutatePayloadAndExpectFail([](rapidjson::Value &p, rapidjson::Document::AllocatorType &) {
        auto *cfg  = FindMemberInsensitive(p, "config");
        auto *seed = FindMemberInsensitive(*cfg, "seed");
        ASSERT_NE(seed, nullptr);
        seed->SetInt(-5);
    });
    mutatePayloadAndExpectFail([](rapidjson::Value &p, rapidjson::Document::AllocatorType &a) {
        auto *cfg = FindMemberInsensitive(p, "config");
        auto *ppm = FindMemberInsensitive(*cfg, "pointsPerSquareMeter");
        ASSERT_NE(ppm, nullptr);
        ppm->SetString("two", a);
    });
    mutatePayloadAndExpectFail([](rapidjson::Value &p, rapidjson::Document::AllocatorType &) {
        auto *cfg   = FindMemberInsensitive(p, "config");
        auto *excl  = FindMemberInsensitive(*cfg, "exclusion");
        auto *boxes = FindMemberInsensitive(*excl, "boxes");
        ASSERT_NE(boxes, nullptr);
        boxes->SetObject();
    });
    mutatePayloadAndExpectFail([](rapidjson::Value &p, rapidjson::Document::AllocatorType &a) {
        auto *cfg       = FindMemberInsensitive(p, "config");
        auto *excl      = FindMemberInsensitive(*cfg, "exclusion");
        auto *corridors = FindMemberInsensitive(*excl, "corridors");
        ASSERT_NE(corridors, nullptr);
        ASSERT_TRUE(corridors->IsArray() && !corridors->Empty());
        auto *hw = FindMemberInsensitive((*corridors)[0], "halfWidth");
        ASSERT_NE(hw, nullptr);
        hw->SetString("wide", a);
    });

    // Palette / biome / species type mismatches and malformed UUID.
    mutatePayloadAndExpectFail([](rapidjson::Value &p, rapidjson::Document::AllocatorType &a) {
        auto *pal    = FindMemberInsensitive(p, "palette");
        auto *biomes = FindMemberInsensitive(*pal, "biomes");
        ASSERT_NE(biomes, nullptr);
        ASSERT_TRUE(biomes->IsArray() && !biomes->Empty());
        auto *id = FindMemberInsensitive((*biomes)[0], "id");
        ASSERT_NE(id, nullptr);
        id->SetString("biome_zero", a);
    });
    mutatePayloadAndExpectFail([](rapidjson::Value &p, rapidjson::Document::AllocatorType &) {
        auto *pal     = FindMemberInsensitive(p, "palette");
        auto *biomes  = FindMemberInsensitive(*pal, "biomes");
        auto *species = FindMemberInsensitive((*biomes)[0], "species");
        ASSERT_NE(species, nullptr);
        ASSERT_TRUE(species->IsArray() && !species->Empty());
        auto *mesh = FindMemberInsensitive((*species)[0], "mesh");
        ASSERT_NE(mesh, nullptr);
        mesh->SetUint(123u);
    });
    mutatePayloadAndExpectFail([](rapidjson::Value &p, rapidjson::Document::AllocatorType &a) {
        auto *pal     = FindMemberInsensitive(p, "palette");
        auto *biomes  = FindMemberInsensitive(*pal, "biomes");
        auto *species = FindMemberInsensitive((*biomes)[0], "species");
        auto *mesh    = FindMemberInsensitive((*species)[0], "mesh");
        ASSERT_NE(mesh, nullptr);
        mesh->SetString("not-a-valid-uuid", a);
    });

    // Instance field mismatches (wrong vector length, wrong scalar types).
    mutatePayloadAndExpectFail([](rapidjson::Value &p, rapidjson::Document::AllocatorType &a) {
        auto *insts = FindMemberInsensitive(p, "instances");
        ASSERT_NE(insts, nullptr);
        ASSERT_TRUE(insts->IsArray() && !insts->Empty());
        auto *pos = FindMemberInsensitive((*insts)[0], "position");
        ASSERT_NE(pos, nullptr);
        pos->SetString("origin", a);
    });
    mutatePayloadAndExpectFail([](rapidjson::Value &p, rapidjson::Document::AllocatorType &a) {
        auto *insts = FindMemberInsensitive(p, "instances");
        ASSERT_NE(insts, nullptr);
        ASSERT_TRUE(insts->IsArray() && !insts->Empty());
        auto *pos = FindMemberInsensitive((*insts)[0], "position");
        ASSERT_NE(pos, nullptr);
        pos->SetArray();
        pos->PushBack(1.0, a);
        pos->PushBack(2.0, a);
    });
    mutatePayloadAndExpectFail([](rapidjson::Value &p, rapidjson::Document::AllocatorType &a) {
        auto *insts = FindMemberInsensitive(p, "instances");
        auto *scale = FindMemberInsensitive((*insts)[0], "scale");
        ASSERT_NE(scale, nullptr);
        scale->SetString("big", a);
    });
    mutatePayloadAndExpectFail([](rapidjson::Value &p, rapidjson::Document::AllocatorType &) {
        auto *insts   = FindMemberInsensitive(p, "instances");
        auto *biomeId = FindMemberInsensitive((*insts)[0], "biomeId");
        ASSERT_NE(biomeId, nullptr);
        biomeId->SetInt(-1);
    });
}

TEST(VegetationSourceCodecBlindTest, RejectsOutOfRangeDensityBytesWithoutClobbering)
{
    const std::string baseJson = MakeRichSourceData().ToJson();

    const auto mutateDensityData = [&](auto &&fillArray) {
        rapidjson::Document doc;
        doc.Parse(baseJson.data(), baseJson.size());
        ASSERT_FALSE(doc.HasParseError());
        auto *payload = FindPayloadObject(doc);
        ASSERT_NE(payload, nullptr);
        auto *maps = FindMemberInsensitive(*payload, "densityMaps");
        ASSERT_NE(maps, nullptr);
        ASSERT_TRUE(maps->IsArray() && !maps->Empty());
        auto *data = FindMemberInsensitive((*maps)[0], "data");
        ASSERT_NE(data, nullptr);
        data->SetArray();
        fillArray(*data, doc.GetAllocator());
        ExpectParseFailsPreservingSentinel(StringifyJson(doc));
    };

    // Just above UINT8_MAX (256), larger positive ints, UINT32_MAX.
    mutateDensityData([](rapidjson::Value &arr, rapidjson::Document::AllocatorType &a) { arr.PushBack(256u, a); });
    mutateDensityData([](rapidjson::Value &arr, rapidjson::Document::AllocatorType &a) { arr.PushBack(1000u, a); });
    mutateDensityData([](rapidjson::Value &arr, rapidjson::Document::AllocatorType &a) { arr.PushBack(4294967295u, a); });

    // Valid prefix bytes followed by an out-of-range byte.
    mutateDensityData([](rapidjson::Value &arr, rapidjson::Document::AllocatorType &a) {
        arr.PushBack(0u, a);
        arr.PushBack(128u, a);
        arr.PushBack(255u, a);
        arr.PushBack(256u, a);
    });

    // Negative integers, floating-point values, and string elements.
    mutateDensityData([](rapidjson::Value &arr, rapidjson::Document::AllocatorType &a) { arr.PushBack(-1, a); });
    mutateDensityData([](rapidjson::Value &arr, rapidjson::Document::AllocatorType &a) { arr.PushBack(-128, a); });
    mutateDensityData([](rapidjson::Value &arr, rapidjson::Document::AllocatorType &a) { arr.PushBack(12.5, a); });
    mutateDensityData([](rapidjson::Value &arr, rapidjson::Document::AllocatorType &a) {
        arr.PushBack(rapidjson::Value("255", a), a);
    });
}

TEST(VegetationSourceCodecBlindTest, RejectsExcessiveArrayCountsWithoutClobbering)
{
    constexpr size_t             kExcessiveCount = (size_t{1} << 20u) + 1u;
    const std::string            baseJson        = MakeRichSourceData().ToJson();
    const std::string            hugeArrayJson   = MakeRepeatedEmptyObjectArray(kExcessiveCount);
    static constexpr const char *kPlaceholder    = "__BLIND_EXCESSIVE_ARRAY__";
    const std::string            quotedMarker    = std::string("\"") + kPlaceholder + "\"";

    const auto testOversizedField = [&](auto &&selectField) {
        rapidjson::Document doc;
        doc.Parse(baseJson.data(), baseJson.size());
        ASSERT_FALSE(doc.HasParseError());
        auto *payload = FindPayloadObject(doc);
        ASSERT_NE(payload, nullptr);
        auto *field = selectField(*payload);
        ASSERT_NE(field, nullptr);
        field->SetString(kPlaceholder, doc.GetAllocator());

        std::string  jsonText = StringifyJson(doc);
        const size_t pos      = jsonText.find(quotedMarker);
        ASSERT_NE(pos, std::string::npos);
        jsonText.replace(pos, quotedMarker.size(), hugeArrayJson);

        ExpectParseFailsPreservingSentinel(jsonText);
    };

    testOversizedField([](rapidjson::Value &p) {
        auto *pal = FindMemberInsensitive(p, "palette");
        return pal != nullptr ? FindMemberInsensitive(*pal, "biomes") : nullptr;
    });
    testOversizedField([](rapidjson::Value &p) { return FindMemberInsensitive(p, "densityMaps"); });
    testOversizedField([](rapidjson::Value &p) { return FindMemberInsensitive(p, "instances"); });
    testOversizedField([](rapidjson::Value &p) {
        auto *cfg  = FindMemberInsensitive(p, "config");
        auto *excl = cfg != nullptr ? FindMemberInsensitive(*cfg, "exclusion") : nullptr;
        return excl != nullptr ? FindMemberInsensitive(*excl, "boxes") : nullptr;
    });
}
