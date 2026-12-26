#include <core/util/Uuid.h>
#include <pcg/city/builder/CityBuilder.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <span>
#include <string>
#include <vector>

using namespace sky;
using namespace sky::pcg::city;

TEST(CityBuilderTargetSelectionBlindTest, RequestTargetDefaultsEmptyAndStoresExplicitValue)
{
    CityBuildRequest req;
    EXPECT_TRUE(req.target.empty());
    req.target = "windows";
    EXPECT_EQ(req.target, "windows");
}

TEST(CityBuilderTargetSelectionBlindTest, ExplicitTargetSelectsExactSingleEntryRegardlessOfOrderOrSiblings)
{
    const Uuid modA = Uuid::CreateWithSeed(101);
    const Uuid modB = Uuid::CreateWithSeed(202);

    const std::vector<ModuleStatisticsRecordRef> records = {
        {modB, "windows"},
        {modA, "macos"},
        {modB, "macos"},
        {modA, "windows"},
        {modA, "linux"},
        {modA, "common"},
    };

    struct ExpectedHit {
        std::string target;
        size_t      index;
    };

    const std::vector<ExpectedHit> hits = {
        {"macos",   1u},
        {"windows", 3u},
        {"linux",   4u},
        {"common",  5u},
    };

    for (const auto &hit : hits) {
        size_t      outIndex = 9999u;
        std::string outError = "stale";
        EXPECT_TRUE(SelectModuleStatisticsIndex(records, modA, hit.target, outIndex, outError)) << hit.target;
        EXPECT_EQ(outIndex, hit.index) << hit.target;
    }

    // Reversed record ordering still resolves to the exact index of the requested target.
    auto reversed = records;
    std::reverse(reversed.begin(), reversed.end());
    size_t      revIndex = 9999u;
    std::string revError;
    ASSERT_TRUE(SelectModuleStatisticsIndex(reversed, modA, "windows", revIndex, revError));
    EXPECT_EQ(reversed[revIndex].sourceUuid, modA);
    EXPECT_EQ(reversed[revIndex].target, "windows");
}

TEST(CityBuilderTargetSelectionBlindTest, ExplicitTargetRejectsMissingCaseMismatchAndEmptyRecordsPreservingOutIndex)
{
    const Uuid modA       = Uuid::CreateWithSeed(301);
    const Uuid modMissing = Uuid::CreateWithSeed(302);

    const std::vector<ModuleStatisticsRecordRef> records = {
        {modA, "windows"},
        {modA, "macos"},
    };

    const size_t kSentinel = 777u;

    for (const char *badTarget : {"android", "Windows", "MACOS", "common", "linux"}) {
        size_t      outIndex = kSentinel;
        std::string outError;
        EXPECT_FALSE(SelectModuleStatisticsIndex(records, modA, badTarget, outIndex, outError)) << badTarget;
        EXPECT_EQ(outIndex, kSentinel) << badTarget;
        EXPECT_FALSE(outError.empty()) << badTarget;
    }

    {
        size_t      outIndex = kSentinel;
        std::string outError;
        EXPECT_FALSE(SelectModuleStatisticsIndex(records, modMissing, "windows", outIndex, outError));
        EXPECT_EQ(outIndex, kSentinel);
        EXPECT_FALSE(outError.empty());
    }

    {
        const std::vector<ModuleStatisticsRecordRef> empty;
        size_t                                       outIndex = kSentinel;
        std::string                                  outError;
        EXPECT_FALSE(SelectModuleStatisticsIndex(empty, modA, "windows", outIndex, outError));
        EXPECT_EQ(outIndex, kSentinel);
        EXPECT_FALSE(outError.empty());
    }
}

TEST(CityBuilderTargetSelectionBlindTest, ExplicitTargetRejectsDuplicateEntriesForRequestedTarget)
{
    const Uuid modA = Uuid::CreateWithSeed(401);
    const Uuid modB = Uuid::CreateWithSeed(402);

    const std::vector<ModuleStatisticsRecordRef> records = {
        {modA, "windows"},
        {modA, "macos"},
        {modB, "windows"},
        {modA, "windows"},
    };

    const size_t kSentinel = 888u;
    {
        size_t      outIndex = kSentinel;
        std::string outError;
        EXPECT_FALSE(SelectModuleStatisticsIndex(records, modA, "windows", outIndex, outError));
        EXPECT_EQ(outIndex, kSentinel);
        EXPECT_FALSE(outError.empty());
    }

    // Sibling unique target "macos" for the same module still selects cleanly.
    {
        size_t      outIndex = kSentinel;
        std::string outError;
        EXPECT_TRUE(SelectModuleStatisticsIndex(records, modA, "macos", outIndex, outError));
        EXPECT_EQ(outIndex, 1u);
    }

    // Duplicate "common" target must also fail closed when requested explicitly.
    const std::vector<ModuleStatisticsRecordRef> dupCommon = {
        {modA, "common"},
        {modA, "common"},
    };
    {
        size_t      outIndex = kSentinel;
        std::string outError;
        EXPECT_FALSE(SelectModuleStatisticsIndex(dupCommon, modA, "common", outIndex, outError));
        EXPECT_EQ(outIndex, kSentinel);
        EXPECT_FALSE(outError.empty());
    }
}

TEST(CityBuilderTargetSelectionBlindTest, EmptyTargetSucceedsForUniqueSingleMatchingEntry)
{
    const Uuid modA = Uuid::CreateWithSeed(501);
    const Uuid modB = Uuid::CreateWithSeed(502);

    for (const char *onlyTarget : {"common", "windows", "macos", "android", ""}) {
        const std::vector<ModuleStatisticsRecordRef> records = {
            {modB, "windows"},
            {modB, "macos"},
            {modA, onlyTarget},
            {modB, "linux"},
        };

        size_t      outIndex = 9999u;
        std::string outError;
        EXPECT_TRUE(SelectModuleStatisticsIndex(records, modA, "", outIndex, outError)) << onlyTarget;
        EXPECT_EQ(outIndex, 2u) << onlyTarget;
    }
}

TEST(CityBuilderTargetSelectionBlindTest, EmptyTargetRejectsZeroMatchesAndPreservesOutIndex)
{
    const Uuid   modA      = Uuid::CreateWithSeed(601);
    const Uuid   modB      = Uuid::CreateWithSeed(602);
    const size_t kSentinel = 555u;

    {
        const std::vector<ModuleStatisticsRecordRef> empty;
        size_t                                       outIndex = kSentinel;
        std::string                                  outError;
        EXPECT_FALSE(SelectModuleStatisticsIndex(empty, modA, "", outIndex, outError));
        EXPECT_EQ(outIndex, kSentinel);
        EXPECT_FALSE(outError.empty());
    }

    {
        const std::vector<ModuleStatisticsRecordRef> onlyOther = {
            {modB, "windows"},
            {modB, "macos"},
        };
        size_t      outIndex = kSentinel;
        std::string outError;
        EXPECT_FALSE(SelectModuleStatisticsIndex(onlyOther, modA, "", outIndex, outError));
        EXPECT_EQ(outIndex, kSentinel);
        EXPECT_FALSE(outError.empty());
    }
}

TEST(CityBuilderTargetSelectionBlindTest, EmptyTargetRejectsDuplicateSameTargetRegardlessOfOrder)
{
    const Uuid   modA      = Uuid::CreateWithSeed(701);
    const Uuid   modB      = Uuid::CreateWithSeed(702);
    const size_t kSentinel = 666u;

    const std::vector<std::vector<ModuleStatisticsRecordRef>> duplicateCases = {
        {{modA, "windows"}, {modA, "windows"}},
        {{modA, "common"}, {modA, "common"}},
        {{modA, "windows"}, {modB, "macos"}, {modA, "windows"}},
        {{modA, ""}, {modA, ""}},
    };

    for (size_t i = 0; i < duplicateCases.size(); ++i) {
        size_t      outIndex = kSentinel;
        std::string outError;
        EXPECT_FALSE(SelectModuleStatisticsIndex(duplicateCases[i], modA, "", outIndex, outError)) << "case=" << i;
        EXPECT_EQ(outIndex, kSentinel) << "case=" << i;
        EXPECT_FALSE(outError.empty()) << "case=" << i;
    }
}

TEST(CityBuilderTargetSelectionBlindTest, EmptyTargetRejectsMultiTargetEntriesRegardlessOfArrayOrder)
{
    const Uuid   modA      = Uuid::CreateWithSeed(801);
    const Uuid   modB      = Uuid::CreateWithSeed(802);
    const size_t kSentinel = 12345u;

    // Both ["windows","macos"] and ["macos","windows"] (plus common combos) must reject symmetrically.
    const std::vector<std::vector<std::string>> targetOrderings = {
        {"windows", "macos"},
        {"macos",   "windows"},
        {"windows", "common"},
        {"common",  "windows"},
        {"macos",   "common"},
        {"common",  "macos"},
        {"linux",   "macos",   "windows"},
        {"windows", "macos",   "linux"},
    };

    for (const auto &targets : targetOrderings) {
        std::vector<ModuleStatisticsRecordRef> records;
        records.push_back({modB, "windows"});
        for (const auto &t : targets) {
            records.push_back({modA, t});
        }

        size_t      outIndex = kSentinel;
        std::string outError;
        EXPECT_FALSE(SelectModuleStatisticsIndex(records, modA, "", outIndex, outError)) << targets[0];
        EXPECT_EQ(outIndex, kSentinel) << targets[0];
        EXPECT_FALSE(outError.empty()) << targets[0];
    }
}

TEST(CityBuilderTargetSelectionBlindTest, IsolatesNilUuidEntriesFromValidModules)
{
    const Uuid   modA      = Uuid::CreateWithSeed(901);
    const Uuid   nilId{};
    const size_t kSentinel = 333u;

    const std::vector<ModuleStatisticsRecordRef> records = {
        {nilId, "windows"},
        {modA,  "windows"},
        {nilId, "macos"},
    };

    // modA has a unique entry even though nilId appears twice.
    {
        size_t      outIndex = kSentinel;
        std::string outError;
        EXPECT_TRUE(SelectModuleStatisticsIndex(records, modA, "", outIndex, outError));
        EXPECT_EQ(outIndex, 1u);
    }

    // nilId itself is ambiguous for empty target.
    {
        size_t      outIndex = kSentinel;
        std::string outError;
        EXPECT_FALSE(SelectModuleStatisticsIndex(records, nilId, "", outIndex, outError));
        EXPECT_EQ(outIndex, kSentinel);
        EXPECT_FALSE(outError.empty());
    }
}
