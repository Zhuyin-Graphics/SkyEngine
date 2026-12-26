#include <aurora/adaptor/renderer/RenderHostDriver.h>
#include <aurora/renderer/IRenderer.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace sky::aurora::blind_test {
    namespace {

        class StubRenderer final : public IRenderer {
        public:
            PacketSubmitResult TrySubmit(std::unique_ptr<FramePacket> &packet) override
            {
                if (!packet) {
                    return PacketSubmitResult{PacketSubmitStatus::REJECTED, RendererError{RendererErrorCode::INVALID_PACKET, "null"}};
                }
                acceptedSequences.push_back(packet->sequence);
                acceptedDeltas.push_back(packet->deltaSeconds);
                packet.reset();
                return PacketSubmitResult{PacketSubmitStatus::ACCEPTED, {}};
            }

            size_t        PollEvents(std::span<RendererEvent>) override { return 0u; }
            RendererState GetState() const override { return RendererState::RUNNING; }
            RendererInfo  GetInfo() const override { return RendererInfo{.backend = API::VULKAN}; }
            void          RequestShutdown() override {}

            std::vector<uint64_t> acceptedSequences;
            std::vector<float>    acceptedDeltas;
        };

    } // namespace

    TEST(RenderHostDriverObserveEvent, RendererFailureReleasesBoundedInFlightSlot)
    {
        RenderHostDriver driver(1u); // Bounded maxInFlight = 1.
        StubRenderer     renderer;

        EXPECT_TRUE(driver.CanBuildPacket());
        driver.AccumulateDelta(0.016f);
        auto pkt1 = driver.CreateFramePacket();
        ASSERT_NE(pkt1, nullptr);
        const uint64_t seq1 = pkt1->sequence;
        EXPECT_EQ(seq1, 1u);

        const auto res1 = driver.TrySubmit(renderer, pkt1);
        EXPECT_EQ(res1.status, PacketSubmitStatus::ACCEPTED);
        EXPECT_EQ(pkt1, nullptr);
        EXPECT_FALSE(driver.CanBuildPacket());

        // While seq1 is in flight with maxInFlight=1, seq2 must return BUSY and preserve packet ownership.
        driver.AccumulateDelta(0.016f);
        auto pkt2 = driver.CreateFramePacket();
        ASSERT_NE(pkt2, nullptr);
        const auto busyRes = driver.TrySubmit(renderer, pkt2);
        EXPECT_EQ(busyRes.status, PacketSubmitStatus::BUSY);
        EXPECT_NE(pkt2, nullptr);

        // Observing RendererFailure for seq1 must release the in-flight slot so retry succeeds.
        driver.ObserveEvent(RendererFailure{
            .packetSequence = seq1,
            .error          = RendererError{RendererErrorCode::INTERNAL_ERROR, "frame 1 failed"},
        });
        EXPECT_TRUE(driver.CanBuildPacket());

        const auto retryRes = driver.TrySubmit(renderer, pkt2);
        EXPECT_EQ(retryRes.status, PacketSubmitStatus::ACCEPTED);
        EXPECT_EQ(pkt2, nullptr);
        ASSERT_EQ(renderer.acceptedSequences.size(), 2u);
        EXPECT_EQ(renderer.acceptedSequences[1], 2u);
    }

    TEST(RenderHostDriverObserveEvent, MixedFailuresOutOfOrderDuplicateUnknownAndDeviceLostSafe)
    {
        RenderHostDriver driver(2u);
        StubRenderer     renderer;

        driver.AccumulateDelta(0.016f);
        auto p1 = driver.CreateFramePacket();
        ASSERT_EQ(driver.TrySubmit(renderer, p1).status, PacketSubmitStatus::ACCEPTED);
        EXPECT_TRUE(driver.CanBuildPacket());

        driver.AccumulateDelta(0.016f);
        auto p2 = driver.CreateFramePacket();
        ASSERT_EQ(driver.TrySubmit(renderer, p2).status, PacketSubmitStatus::ACCEPTED);
        EXPECT_FALSE(driver.CanBuildPacket());

        driver.AccumulateDelta(0.016f);
        auto p3 = driver.CreateFramePacket();
        EXPECT_EQ(driver.TrySubmit(renderer, p3).status, PacketSubmitStatus::BUSY);
        EXPECT_NE(p3, nullptr);

        // Out-of-order failure for seq 2 frees one slot.
        driver.ObserveEvent(RendererFailure{.packetSequence = 2u, .error = {RendererErrorCode::INTERNAL_ERROR, "seq2 failed"}});
        EXPECT_TRUE(driver.CanBuildPacket());
        ASSERT_EQ(driver.TrySubmit(renderer, p3).status, PacketSubmitStatus::ACCEPTED);
        EXPECT_FALSE(driver.CanBuildPacket());

        // Duplicate failure for already-removed seq 2 and unknown seq 999 must be harmless no-ops.
        driver.ObserveEvent(RendererFailure{.packetSequence = 2u, .error = {RendererErrorCode::INTERNAL_ERROR, "dup"}});
        driver.ObserveEvent(RendererFailure{.packetSequence = 999u, .error = {RendererErrorCode::INTERNAL_ERROR, "unknown"}});
        EXPECT_FALSE(driver.CanBuildPacket());

        // FrameCompleted frees seq 1; DEVICE_LOST failure frees seq 3 cleanly.
        driver.ObserveEvent(FrameCompleted{.sequence = 1u, .submissionSerial = 1u});
        EXPECT_TRUE(driver.CanBuildPacket());
        driver.ObserveEvent(RendererFailure{.packetSequence = 3u, .error = {RendererErrorCode::DEVICE_LOST, "lost"}});
        EXPECT_TRUE(driver.CanBuildPacket());

        // Subsequent submission on a replacement renderer succeeds without stalling.
        StubRenderer replacement;
        driver.AccumulateDelta(0.032f);
        auto p4 = driver.CreateFramePacket();
        ASSERT_EQ(driver.TrySubmit(replacement, p4).status, PacketSubmitStatus::ACCEPTED);
        ASSERT_EQ(replacement.acceptedSequences.size(), 1u);
        EXPECT_EQ(replacement.acceptedSequences[0], 4u);

        driver.Reset();
        EXPECT_TRUE(driver.CanBuildPacket());
    }

} // namespace sky::aurora::blind_test
