/**
 * @file tests/unit/test_vhci_attach_helper.cpp
 * @brief Request checks of the setgid vhci_hcd attach helper, against a fake attach file.
 *
 * `/dev/null` stands in for `/dev/uhid`: the rdev check is exercised with its device number.
 */

// standard includes
#include <array>
#include <atomic>
#include <cerrno>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <vector>

// platform includes
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

// local includes
#include "fixtures/fixtures.hpp"
#include "platform/linux/vhci_attach/vhci_attach.h"

namespace {
  namespace fs = std::filesystem;

  class VhciAttachHelperTest: public testing::Test {
  protected:
    void SetUp() override {
      static std::atomic_int sequence = 0;
      root_ = fs::temp_directory_path() / std::format("lvh-vhci-attach-test-{}-{}", ::getpid(), sequence++);
      fs::create_directories(root_);
      std::ofstream {attach_path()};
      ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, stream_.data()), 0);
      uhid_ = ::open("/dev/null", O_RDWR | O_CLOEXEC);
      ASSERT_GE(uhid_, 0);
      struct stat status {};
      ASSERT_EQ(::fstat(uhid_, &status), 0);
      uhid_rdev_ = status.st_rdev;
    }

    void TearDown() override {
      for (const auto fd : {stream_[0], stream_[1], uhid_}) {
        if (fd >= 0) {
          ::close(fd);
        }
      }
      std::error_code error;
      fs::remove_all(root_, error);
    }

    fs::path attach_path() const {
      return root_ / "attach";
    }

    int run(std::vector<std::string> arguments, int socket_fd, int uhid_fd) {
      std::vector<char *> argv;
      arguments.insert(arguments.begin(), "lvh-vhci-attach");
      for (auto &argument : arguments) {
        argv.push_back(argument.data());
      }
      argv.push_back(nullptr);
      return lvh_vhci_attach(attach_path().c_str(), uhid_rdev_, socket_fd, uhid_fd, static_cast<int>(argv.size() - 1U), argv.data());
    }

    int run(std::vector<std::string> arguments) {
      return run(std::move(arguments), stream_[1], uhid_);
    }

    std::string written() const {
      std::ifstream file {attach_path()};
      return {std::istreambuf_iterator<char> {file}, std::istreambuf_iterator<char> {}};
    }

    fs::path root_;
    std::array<int, 2> stream_ {-1, -1};
    int uhid_ = -1;
    dev_t uhid_rdev_ = 0;
  };
}  // namespace

TEST_F(VhciAttachHelperTest, WritesTheRequestWithTheSocketDescriptor) {
  EXPECT_EQ(run({"3", "65540", "2"}), 0);
  EXPECT_EQ(written(), std::format("3 {} 65540 2", stream_[1]));
}

TEST_F(VhciAttachHelperTest, AcceptsTheExtremesOfEachRange) {
  EXPECT_EQ(run({"4095", "4294967295", "3"}), 0);
  EXPECT_EQ(written(), std::format("4095 {} 4294967295 3", stream_[1]));
  EXPECT_EQ(run({"0", "0", "1"}), 0);
}

TEST_F(VhciAttachHelperTest, RefusesMalformedArguments) {
  const std::vector<std::vector<std::string>> malformed {
    {},
    {"1", "2"},
    {"1", "2", "2", "4"},
    {"", "1", "2"},
    {"-1", "1", "2"},
    {"+1", "1", "2"},
    {" 1", "1", "2"},
    {"1x", "1", "2"},
    {"4096", "1", "2"},
    {"1", "4294967296", "2"},
    {"1", "99999999999999999999999", "2"},
    {"1", "1", "0"},
    {"1", "1", "4"},
    {"1", "1", "9"},
  };
  for (const auto &arguments : malformed) {
    EXPECT_EQ(run(arguments), LVH_VHCI_ATTACH_EXIT_USAGE) << ::testing::PrintToString(arguments);
  }
  EXPECT_EQ(lvh_vhci_attach(attach_path().c_str(), uhid_rdev_, stream_[1], uhid_, 4, nullptr), LVH_VHCI_ATTACH_EXIT_USAGE);
  EXPECT_EQ(written(), "");
}

TEST_F(VhciAttachHelperTest, RefusesAnythingButAStreamSocket) {
  std::array<int, 2> pipe_fds {-1, -1};
  ASSERT_EQ(::pipe(pipe_fds.data()), 0);
  std::array<int, 2> datagram {-1, -1};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, datagram.data()), 0);

  EXPECT_EQ(run({"1", "1", "2"}, pipe_fds[0], uhid_), LVH_VHCI_ATTACH_EXIT_SOCKET);
  EXPECT_EQ(run({"1", "1", "2"}, datagram[0], uhid_), LVH_VHCI_ATTACH_EXIT_SOCKET);
  EXPECT_EQ(run({"1", "1", "2"}, uhid_, uhid_), LVH_VHCI_ATTACH_EXIT_SOCKET);
  EXPECT_EQ(run({"1", "1", "2"}, 1000, uhid_), LVH_VHCI_ATTACH_EXIT_SOCKET) << "closed descriptor";
  for (const auto fd : {pipe_fds[0], pipe_fds[1], datagram[0], datagram[1]}) {
    ::close(fd);
  }
  EXPECT_EQ(written(), "");
}

TEST_F(VhciAttachHelperTest, RefusesAnythingButAReadWriteUhid) {
  const auto read_only = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
  const auto write_only = ::open("/dev/null", O_WRONLY | O_CLOEXEC);
  const auto other_device = ::open("/dev/zero", O_RDWR | O_CLOEXEC);
  const auto regular = ::open(attach_path().c_str(), O_RDWR | O_CLOEXEC);
  ASSERT_TRUE(read_only >= 0 && write_only >= 0 && other_device >= 0 && regular >= 0);

  EXPECT_EQ(run({"1", "1", "2"}, stream_[1], read_only), LVH_VHCI_ATTACH_EXIT_UHID);
  EXPECT_EQ(run({"1", "1", "2"}, stream_[1], write_only), LVH_VHCI_ATTACH_EXIT_UHID);
  EXPECT_EQ(run({"1", "1", "2"}, stream_[1], other_device), LVH_VHCI_ATTACH_EXIT_UHID);
  EXPECT_EQ(run({"1", "1", "2"}, stream_[1], regular), LVH_VHCI_ATTACH_EXIT_UHID);
  EXPECT_EQ(run({"1", "1", "2"}, stream_[1], 1000), LVH_VHCI_ATTACH_EXIT_UHID) << "closed descriptor";
  for (const auto fd : {read_only, write_only, other_device, regular}) {
    ::close(fd);
  }
  EXPECT_EQ(written(), "");
}

TEST_F(VhciAttachHelperTest, ReturnsTheErrnoOfTheAttachWrite) {
  fs::remove(attach_path());
  EXPECT_EQ(run({"1", "1", "2"}), ENOENT);
  if (::geteuid() == 0) {
    GTEST_SKIP() << "root ignores file modes";
  }
  std::ofstream {attach_path()};
  fs::permissions(attach_path(), fs::perms::owner_read);
  EXPECT_EQ(run({"1", "1", "2"}), EACCES);
}
