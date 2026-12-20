//
// Created on 2026/12/13.
//

#include <framework/serialization/SerializationContext.h>
#include <gtest/gtest.h>
#include <weather/assets/WeatherArchive.h>
#include <weather/builder/WeatherPresetBuilder.h>

int main(int argc, char **argv)
{
    testing::InitGoogleTest(&argc, argv);
    sky::weather::RegisterWeatherMetadata(sky::SerializationContext::Get());
    sky::weather::RegisterWeatherBuilder();
    return RUN_ALL_TESTS();
}
