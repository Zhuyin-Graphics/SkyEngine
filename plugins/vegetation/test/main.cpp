#include <framework/serialization/SerializationContext.h>
#include <vegetation/VegetationComponentData.h>
#include <vegetation/components/VegetationComponent.h>

#include <gtest/gtest.h>

int main(int argc, char *argv[])
{
    testing::InitGoogleTest(&argc, argv);
    auto *ctx = sky::SerializationContext::Get();
    sky::vegetation::RegisterVegetationMetadata(ctx);
    sky::vegetation::VegetationComponent::Reflect(ctx);
    return RUN_ALL_TESTS();
}
