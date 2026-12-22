#include <unistd.h>

#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "persist/wal.h"

using namespace hermit;
using persist::FsyncPolicy;
using persist::Wal;
using persist::WalStatus;

namespace {

struct TmpWal {
  std::string path = (std::filesystem::temp_directory_path() /
                      ("hermit_group_" + std::to_string(::getpid()) + ".resp")).string();
  TmpWal() { std::filesystem::remove(path); }
  ~TmpWal() { std::filesystem::remove(path); }
  std::uintmax_t size() const { return std::filesystem::file_size(path); }
  std::vector<protocol::Command> records() const {
    std::vector<protocol::Command> out;
    Wal wal({path, FsyncPolicy::kNo});
    REQUIRE(wal.replay([&](const protocol::Command& c) { out.push_back(c); }) == WalStatus::kOk);
    return out;
  }
};

}  // namespace

TEST_CASE("Group commit writes nothing until commit, then everything in order", "[wal][group]") {
  TmpWal tmp;
  Wal wal({tmp.path, FsyncPolicy::kAlways});
  REQUIRE(wal.open_for_append() == WalStatus::kOk);
  wal.enable_group_commit();
  REQUIRE(wal.append({"SET", "a", "1"}) == WalStatus::kOk);
  REQUIRE(wal.append({"SET", "b", "2"}) == WalStatus::kOk);
  REQUIRE(tmp.size() == 0);
  REQUIRE(wal.commit() == WalStatus::kOk);
  REQUIRE(tmp.records() == std::vector<protocol::Command>{{"SET", "a", "1"}, {"SET", "b", "2"}});
}

TEST_CASE("Records still buffered at shutdown reach the file", "[wal][group]") {
  TmpWal tmp;
  {
    Wal wal({tmp.path, FsyncPolicy::kEverySec});
    REQUIRE(wal.open_for_append() == WalStatus::kOk);
    wal.enable_group_commit();
    REQUIRE(wal.append({"DEL", "expired"}) == WalStatus::kOk);
  }
  REQUIRE(tmp.records().size() == 1);
}

TEST_CASE("A failed group commit is reported and stays failed", "[wal][group][failure]") {
  Wal wal({"/dev/full", FsyncPolicy::kAlways});
  REQUIRE(wal.open_for_append() == WalStatus::kOk);
  wal.enable_group_commit();
  REQUIRE(wal.commit() == WalStatus::kOk);  // nothing owed yet
  REQUIRE(wal.append({"SET", "a", "1"}) == WalStatus::kOk);
  REQUIRE(wal.commit() == WalStatus::kIoError);
  REQUIRE(wal.commit() == WalStatus::kIoError);
}

TEST_CASE("Concurrent committers lose nothing and keep per-thread order", "[wal][group]") {
  constexpr int kThreads = 8, kEach = 400;
  TmpWal tmp;
  Wal wal({tmp.path, FsyncPolicy::kAlways});
  REQUIRE(wal.open_for_append() == WalStatus::kOk);
  wal.enable_group_commit();
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t)
    threads.emplace_back([&, t] {
      for (int i = 0; i < kEach; ++i)
        if (wal.append({"SET", std::to_string(t), std::to_string(i)}) != WalStatus::kOk ||
            wal.commit() != WalStatus::kOk)
          ++failures;
    });
  for (auto& t : threads) t.join();
  REQUIRE(failures == 0);

  std::vector<int> next(kThreads, 0);
  const auto records = tmp.records();
  REQUIRE(records.size() == static_cast<std::size_t>(kThreads * kEach));
  for (const auto& r : records) REQUIRE(std::stoi(r[2]) == next[std::stoul(r[1])]++);
}
