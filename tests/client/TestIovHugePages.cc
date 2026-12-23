#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fmt/format.h>
#include <folly/ScopeGuard.h>
#include <fstream>
#include <gtest/gtest.h>
#include <semaphore.h>
#include <string>
#include <sys/mman.h>
#include <unistd.h>

#include "common/utils/Uuid.h"
#include "lib/api/hf3fs_fuse_io.h"

#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23
#endif

namespace hf3fs::test {
namespace {
constexpr auto kHugePagesEnv = "HF3FS_USRBIO_IOV_HUGE_PAGES";
constexpr size_t kIovSize = 4 << 20;

// the line of `field` (such as "VmFlags" or "Rss") in the smaps entry of the mapping that starts at `addr`
std::string smapsLine(const void *addr, const std::string &field) {
  std::ifstream smaps("/proc/self/smaps");
  auto prefix = fmt::format("{:x}-", (uintptr_t)addr);
  std::string line;
  bool found = false;
  while (std::getline(smaps, line)) {
    if (!found) {
      found = line.rfind(prefix, 0) == 0;
    } else if (line.rfind(field + ":", 0) == 0) {
      return line;
    }
  }
  return {};
}

size_t smapsBytes(const void *addr, const std::string &field) {
  auto line = smapsLine(addr, field);
  return line.empty() ? 0 : std::stoul(line.substr(field.size() + 1)) << 10;
}

bool advised(const void *addr) { return smapsLine(addr, "VmFlags").find(" hg") != std::string::npos; }

std::string firstLine(const std::string &path) {
  std::ifstream file(path);
  std::string line;
  std::getline(file, line);
  return line;
}

std::string mountOptions(const std::string &mountPoint) {
  std::ifstream mounts("/proc/self/mounts");
  std::string dev, dir, type, opts, rest, found;
  while (mounts >> dev >> dir >> type >> opts && std::getline(mounts, rest)) {
    if (dir == mountPoint) {
      found = opts;
    }
  }
  return found;
}

// whether an advised mapping gets huge pages even on a host with fragmented memory
bool hugePagesExpected(bool byFd) {
  auto defrag = firstLine("/sys/kernel/mm/transparent_hugepage/defrag");
  if (defrag.find("[always]") == std::string::npos && defrag.find("[madvise]") == std::string::npos &&
      defrag.find("[defer+madvise]") == std::string::npos) {
    return false;
  }
  auto shmem = firstLine("/sys/kernel/mm/transparent_hugepage/shmem_enabled");
  if (shmem.find("[deny]") != std::string::npos) {
    return false;
  }
  if (byFd || shmem.find("[force]") != std::string::npos) {
    return shmem.find("[never]") == std::string::npos;
  }
  auto opts = mountOptions("/dev/shm");
  return opts.find("huge=advise") != std::string::npos || opts.find("huge=within_size") != std::string::npos ||
         opts.find("huge=always") != std::string::npos;
}

bool populateSupported() {
  auto *probe = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  EXPECT_NE(probe, MAP_FAILED);
  auto supported = madvise(probe, 4096, MADV_POPULATE_WRITE) == 0;
  munmap(probe, 4096);
  return supported;
}

// Registering a buffer only creates a symlink, so a directory can stand in for a mount.
// The parameter tells whether its "daemon" takes registrations by file descriptor.
class IovHugePages : public ::testing::TestWithParam<bool> {
 protected:
  void SetUp() override {
    unsetenv(kHugePagesEnv);
    mount_ = std::filesystem::temp_directory_path() / fmt::format("iov-huge-pages-{}", Uuid::random().toHexString());
    std::filesystem::create_directories(iovsDir());
    if (GetParam()) {
      std::filesystem::create_symlink("fd-reg", iovsDir() / "features");
    } else {
      semName_ = mount_.filename();
      auto *sem = sem_open(("/" + semName_).c_str(), O_CREAT | O_EXCL, 0600, 0);
      ASSERT_NE(sem, SEM_FAILED);
      sem_close(sem);
      std::filesystem::create_symlink("/dev/shm/sem." + semName_, iovsDir() / "submit-ios");
    }
  }

  void TearDown() override {
    unsetenv(kHugePagesEnv);
    if (!semName_.empty()) {
      sem_unlink(("/" + semName_).c_str());
    }
    std::filesystem::remove_all(mount_);
  }

  std::filesystem::path iovsDir() const { return mount_ / "3fs-virt" / "iovs"; }

  // the target of the only buffer registration
  std::string registration() const {
    for (const auto &entry : std::filesystem::directory_iterator(iovsDir())) {
      if (entry.path().filename() != "features" && entry.path().filename() != "submit-ios") {
        return std::filesystem::read_symlink(entry.path());
      }
    }
    return {};
  }

  std::filesystem::path mount_;
  std::string semName_;
};

TEST_P(IovHugePages, OffByDefault) {
  for (auto value : {"", "no", "1"}) {
    setenv(kHugePagesEnv, value, 1);
    hf3fs_iov iov;
    ASSERT_EQ(hf3fs_iovcreate(&iov, mount_.c_str(), kIovSize, 0, -1), 0) << value;
    SCOPE_EXIT { hf3fs_iovdestroy(&iov); };
    EXPECT_FALSE(advised(iov.base)) << value;
    EXPECT_EQ(smapsBytes(iov.base, "Rss"), 0) << value;
  }
}

TEST_P(IovHugePages, AllocatesAdvisedBuffer) {
  if (access("/sys/kernel/mm/transparent_hugepage", F_OK) != 0) {
    GTEST_SKIP() << "kernel built without THP";
  }
  if (!populateSupported()) {
    GTEST_SKIP() << "kernel without MADV_POPULATE_WRITE";
  }

  setenv(kHugePagesEnv, "yes", 1);
  hf3fs_iov iov;
  ASSERT_EQ(hf3fs_iovcreate(&iov, mount_.c_str(), kIovSize, 0, -1), 0);
  SCOPE_EXIT { hf3fs_iovdestroy(&iov); };

  EXPECT_EQ(registration().rfind("fd:", 0) == 0, GetParam()) << registration();
  EXPECT_TRUE(advised(iov.base)) << smapsLine(iov.base, "VmFlags");
  EXPECT_EQ(smapsBytes(iov.base, "Rss"), kIovSize);
  if (hugePagesExpected(GetParam())) {
    EXPECT_EQ(smapsBytes(iov.base, "ShmemPmdMapped"), kIovSize);
  }
}

TEST_P(IovHugePages, LeavesIoRingsAlone) {
  setenv(kHugePagesEnv, "yes", 1);
  hf3fs_ior ior;
  ASSERT_EQ(hf3fs_iorcreate4(&ior, mount_.c_str(), 64, true, 0, 0, -1, 0), 0);
  SCOPE_EXIT { hf3fs_iordestroy(&ior); };
  EXPECT_FALSE(advised(ior.iov.base)) << smapsLine(ior.iov.base, "VmFlags");
}

INSTANTIATE_TEST_SUITE_P(Registration, IovHugePages, ::testing::Bool(), [](const auto &info) {
  return info.param ? "ByFd" : "ByShmPath";
});

}  // namespace
}  // namespace hf3fs::test
