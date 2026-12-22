//
// Created on 2026/09/25.
//

#include "crypto/Sha256.h"

#include <cstring>
#include <gtest/gtest.h>
#include <span>

using namespace sky::net;

TEST(NetworkCryptoTest, Sha256KnownVector)
{
    const char *message = "abc";
    const Sha256Digest digest =
        Sha256(std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(message), 3));

    const uint8_t expected[32] = {0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
                                  0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17,
                                  0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
    EXPECT_EQ(0, std::memcmp(digest.data(), expected, sizeof(expected)));
}

TEST(NetworkCryptoTest, HmacSha256Rfc4231Case1)
{
    uint8_t key[20];
    std::memset(key, 0x0b, sizeof(key));
    const char *message = "Hi There";
    const Sha256Digest digest =
        HmacSha256(std::span<const uint8_t>(key, sizeof(key)),
                   std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(message), 8));

    const uint8_t expected[32] = {0xb0, 0x34, 0x4c, 0x61, 0xd8, 0xdb, 0x38, 0x53, 0x5c, 0xa8, 0xaf,
                                  0xce, 0xaf, 0x0b, 0xf1, 0x2b, 0x88, 0x1d, 0xc2, 0x00, 0xc9, 0x83,
                                  0x3d, 0xa7, 0x26, 0xe9, 0x37, 0x6c, 0x2e, 0x32, 0xcf, 0xf7};
    EXPECT_EQ(0, std::memcmp(digest.data(), expected, sizeof(expected)));
}

TEST(NetworkCryptoTest, HmacSha256Rfc4231Case6LongKey)
{
    uint8_t key[131];
    std::memset(key, 0xaa, sizeof(key));
    const char *message = "Test Using Larger Than Block-Size Key - Hash Key First";
    const Sha256Digest digest =
        HmacSha256(std::span<const uint8_t>(key, sizeof(key)),
                   std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(message), std::strlen(message)));

    const uint8_t expected[32] = {0x60, 0xe4, 0x31, 0x59, 0x1e, 0xe0, 0xb6, 0x7f, 0x0d, 0x8a, 0x26,
                                  0xaa, 0xcb, 0xf5, 0xb7, 0x7f, 0x8e, 0x0b, 0xc6, 0x21, 0x37, 0x28,
                                  0xc5, 0x14, 0x05, 0x46, 0x04, 0x0f, 0x0e, 0xe3, 0x7f, 0x54};
    EXPECT_EQ(0, std::memcmp(digest.data(), expected, sizeof(expected)));
}

TEST(NetworkCryptoTest, HmacSha256LargePayload)
{
    const uint8_t key[4] = {'k', 'e', 'y', '!'};
    uint8_t       data[512];
    for (size_t i = 0; i < sizeof(data); ++i) {
        data[i] = static_cast<uint8_t>(i & 0xFFu);
    }
    const Sha256Digest digest =
        HmacSha256(std::span<const uint8_t>(key, sizeof(key)),
                   std::span<const uint8_t>(data, sizeof(data)));

    uint8_t padded[64] = {};
    std::memcpy(padded, key, sizeof(key));
    uint8_t inner[64 + sizeof(data)];
    for (size_t i = 0; i < 64u; ++i) {
        inner[i] = static_cast<uint8_t>(padded[i] ^ 0x36u);
    }
    std::memcpy(inner + 64u, data, sizeof(data));
    const Sha256Digest innerDigest = Sha256(inner);
    uint8_t            outer[64 + 32];
    for (size_t i = 0; i < 64u; ++i) {
        outer[i] = static_cast<uint8_t>(padded[i] ^ 0x5cu);
    }
    std::memcpy(outer + 64u, innerDigest.data(), innerDigest.size());
    const Sha256Digest expected = Sha256(outer);
    EXPECT_EQ(digest, expected);
}
