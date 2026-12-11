/**
 * @file tests/unit/test_usbip_device.cpp
 * @brief Unit tests for the device side of USB/IP connections.
 */

// standard includes
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

// platform includes
#include <sys/socket.h>
#include <unistd.h>

// local includes
#include "fixtures/fixtures.hpp"
#include "fixtures/usbip_host.hpp"
#include "platform/linux/usbip_device.hpp"

namespace {
  namespace usbip = lvh::detail::usbip;
  using Bytes = std::vector<std::uint8_t>;

  /**
   * @brief Records requests; endpoint 1 IN serves queued chunks, endpoint 2 OUT stalls.
   */
  class RecordingFunction final: public usbip::Function {
  public:
    usbip::ControlReply control(const usbip::SetupPacket &setup, std::span<const std::uint8_t> data) override {
      setups.push_back(setup);
      control_data.assign(data.begin(), data.end());
      if (setup.request == 0xFF) {
        return {.stall = true};
      }
      return {.stall = false, .data = Bytes(100, 0xAB)};
    }

    bool write(std::uint8_t endpoint, std::span<const std::uint8_t> data) override {
      writes.emplace_back(endpoint, Bytes(data.begin(), data.end()));
      return endpoint != 2U;
    }

    std::optional<Bytes> read(std::uint8_t endpoint, std::size_t capacity) override {
      reads.push_back(endpoint);
      if (endpoint != 1U || queued.empty()) {
        return std::nullopt;
      }
      auto chunk = queued.front();
      queued.pop_front();
      chunk.resize(std::min(chunk.size(), capacity));
      return chunk;
    }

    std::vector<usbip::SetupPacket> setups;
    Bytes control_data;
    std::vector<std::pair<std::uint8_t, Bytes>> writes;
    std::vector<std::uint8_t> reads;
    std::deque<Bytes> queued;
  };

  class UsbipDeviceTest: public testing::Test {
  protected:
    void SetUp() override {
      ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets_.data()), 0);
      server_.emplace(sockets_[0], function_);
      host_.emplace(sockets_[1]);
    }

    void TearDown() override {
      for (const auto fd : sockets_) {
        if (fd >= 0) {
          ::close(fd);
        }
      }
    }

    void close_host() {
      ::close(sockets_[1]);
      sockets_[1] = -1;
    }

    RecordingFunction function_;
    std::array<int, 2> sockets_ {-1, -1};
    std::optional<usbip::DeviceServer> server_;
    std::optional<lvh::test::UsbipHost> host_;
  };
}  // namespace

TEST_F(UsbipDeviceTest, AnswersControlRequestsClippedToTheirLength) {
  const Bytes setup {0x80, 0x06, 0x00, 0x01, 0x00, 0x00, 0x12, 0x00};
  const auto seqnum = host_->post(0, true, 18, setup);

  ASSERT_TRUE(server_->receive());
  const auto reply = host_->wait(seqnum);
  ASSERT_TRUE(reply.has_value());
  EXPECT_EQ(reply->command, 3U);
  EXPECT_EQ(reply->status, usbip::status_ok);
  EXPECT_EQ(reply->data, Bytes(18, 0xAB));
  ASSERT_EQ(function_.setups.size(), 1U);
  EXPECT_EQ(function_.setups[0].request_type, 0x80U);
  EXPECT_EQ(function_.setups[0].request, 0x06U);
  EXPECT_EQ(function_.setups[0].value, 0x0100U);
  EXPECT_EQ(function_.setups[0].length, 18U);
}

TEST_F(UsbipDeviceTest, PassesControlOutDataAndReturnsNoData) {
  const Bytes setup {0x21, 0x09, 0x02, 0x02, 0x00, 0x00, 0x03, 0x00};
  const auto seqnum = host_->post(0, false, 0, setup, {0x02, 0x50, 0x01});

  ASSERT_TRUE(server_->receive());
  const auto reply = host_->wait(seqnum);
  ASSERT_TRUE(reply.has_value());
  EXPECT_EQ(reply->status, usbip::status_ok);
  EXPECT_TRUE(reply->data.empty());
  EXPECT_EQ(function_.control_data, (Bytes {0x02, 0x50, 0x01}));
}

TEST_F(UsbipDeviceTest, StallsWhatTheFunctionRejects) {
  const auto control = host_->control(0x80, 0xFF, 0, 0, 8);
  static_cast<void>(control);
  const auto out = host_->post(2, false, 0, {}, {1, 2, 3});
  ASSERT_TRUE(server_->receive());

  const auto reply = host_->wait(out);
  ASSERT_TRUE(reply.has_value());
  EXPECT_EQ(reply->status, usbip::status_stall);
  EXPECT_EQ(function_.writes.size(), 1U);
}

TEST_F(UsbipDeviceTest, KeepsInTransfersPendingUntilTheFunctionHasData) {
  const auto first = host_->post(1, true, 64);
  const auto second = host_->post(1, true, 4);
  ASSERT_TRUE(server_->receive());
  EXPECT_FALSE(host_->next(std::chrono::milliseconds {20}).has_value());

  function_.queued.push_back(Bytes(70, 1));
  function_.queued.push_back(Bytes(70, 2));
  ASSERT_TRUE(server_->service());

  const auto one = host_->wait(first);
  const auto two = host_->wait(second);
  ASSERT_TRUE(one && two);
  EXPECT_EQ(one->data, Bytes(64, 1));
  EXPECT_EQ(two->data, Bytes(4, 2));
}

TEST_F(UsbipDeviceTest, ReassemblesPdusSplitAcrossReads) {
  std::vector<std::uint8_t> pdu(48, 0);
  pdu[3] = 1;
  pdu[7] = 9;
  pdu[0x13] = 1;
  pdu[0x1B] = 4;
  pdu[0x20] = pdu[0x21] = pdu[0x22] = pdu[0x23] = 0xFF;
  pdu.insert(pdu.end(), {9, 8, 7, 6});

  host_->write_all(Bytes(pdu.begin(), pdu.begin() + 30));
  ASSERT_TRUE(server_->receive());
  EXPECT_TRUE(function_.writes.empty());
  host_->write_all(Bytes(pdu.begin() + 30, pdu.end()));
  ASSERT_TRUE(server_->receive());

  ASSERT_EQ(function_.writes.size(), 1U);
  EXPECT_EQ(function_.writes[0].first, 1U);
  EXPECT_EQ(function_.writes[0].second, (Bytes {9, 8, 7, 6}));
  const auto reply = host_->wait(9);
  ASSERT_TRUE(reply.has_value());
  EXPECT_EQ(reply->status, usbip::status_ok);
}

TEST_F(UsbipDeviceTest, ForgetsUnlinkedTransfers) {
  const auto pending = host_->post(1, true, 64);
  ASSERT_TRUE(server_->receive());
  const auto unlink = host_->unlink(pending);
  ASSERT_TRUE(server_->receive());

  const auto reply = host_->wait(unlink);
  ASSERT_TRUE(reply.has_value());
  EXPECT_EQ(reply->command, 4U);
  EXPECT_EQ(reply->status, usbip::status_unlinked);

  function_.queued.push_back(Bytes(8, 1));
  ASSERT_TRUE(server_->service());
  EXPECT_FALSE(host_->next(std::chrono::milliseconds {20}).has_value()) << "an unlinked URB must never complete";
  EXPECT_EQ(function_.queued.size(), 1U);
}

TEST_F(UsbipDeviceTest, UnlinkAfterCompletionReportsSuccess) {
  function_.queued.push_back(Bytes(8, 1));
  const auto done = host_->post(1, true, 64);
  ASSERT_TRUE(server_->receive());
  ASSERT_TRUE(host_->wait(done).has_value());

  const auto unlink = host_->unlink(done);
  ASSERT_TRUE(server_->receive());
  const auto reply = host_->wait(unlink);
  ASSERT_TRUE(reply.has_value());
  EXPECT_EQ(reply->status, usbip::status_ok);
}

TEST_F(UsbipDeviceTest, FailsOnProtocolErrorsAndClosedHosts) {
  host_->write_all(Bytes(48, 0));
  EXPECT_FALSE(server_->receive());
  EXPECT_EQ(server_->failure(), "unknown USB/IP command 0");
  EXPECT_FALSE(server_->service());
}

TEST_F(UsbipDeviceTest, RefusesIsochronousTransfers) {
  std::vector<std::uint8_t> pdu(48, 0);
  pdu[3] = 1;
  pdu[0x13] = 3;
  pdu[0x0F] = 1;
  pdu[0x23] = 2;
  host_->write_all(pdu);
  EXPECT_FALSE(server_->receive());
  EXPECT_EQ(server_->failure(), "isochronous transfers are not supported");
}

TEST_F(UsbipDeviceTest, RefusesOversizedOutTransfers) {
  std::vector<std::uint8_t> pdu(48, 0);
  pdu[3] = 1;
  pdu[0x13] = 2;
  pdu[0x18] = 0x10;
  host_->write_all(pdu);
  EXPECT_FALSE(server_->receive());
}

TEST_F(UsbipDeviceTest, ReportsAClosedHost) {
  close_host();
  EXPECT_FALSE(server_->receive());
  EXPECT_EQ(server_->failure(), "the host closed the connection");
}

TEST(UsbipStringDescriptorTest, EncodesAsciiAsUtf16) {
  EXPECT_EQ(usbip::string_descriptor("Hi"), (Bytes {6, 3, 'H', 0, 'i', 0}));
  EXPECT_EQ(usbip::string_descriptor(std::string(200, 'x')).size(), 254U);
  EXPECT_EQ(usbip::string_descriptor(""), (Bytes {2, 3}));
}
