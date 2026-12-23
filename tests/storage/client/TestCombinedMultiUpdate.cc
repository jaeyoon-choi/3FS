#include <folly/experimental/coro/BlockingWait.h>
#include <span>
#include <thread>
#include <vector>

#include "client/storage/StorageClientImpl.h"
#include "client/storage/StorageClientMetrics.h"
#include "common/utils/UtcTime.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/Helper.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage::client {
namespace {

using namespace hf3fs::test;

class TestCombinedMultiUpdate : public UnitTestFabric, public ::testing::Test {
 protected:
  TestCombinedMultiUpdate()
      : UnitTestFabric(SystemSetupConfig{8_MB, 1, 2, 2, {folly::fs::temp_directory_path()}}) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
    // This is also the timeout of a request, which includes the connection setup.
    clientConfig_.retry().set_init_wait_time(200_ms);
    clientConfig_.retry().set_max_wait_time(200_ms);
    clientConfig_.retry().set_max_retry_time(3_s);
  }

  void TearDown() override { tearDownStorageSystem(); }

  StorageClientImpl &client() { return dynamic_cast<StorageClientImpl &>(*storageClient_); }

  UpdateOp inlineWrite(uint32_t index, uint8_t *data = nullptr, IOBuffer *buffer = nullptr) {
    return client().createWriteUpdate(firstChainId_,
                                      ChunkId(1, index),
                                      0,
                                      data_.size(),
                                      setupConfig_.chunk_size(),
                                      data ? data : data_.data(),
                                      buffer,
                                      UpdateFlags::InlineChunk,
                                      "",
                                      "tag");
  }

  // Sends the last lastGroupSize ops as one multi update and every other op as its own, all in one call.
  void execute(std::vector<UpdateOp> &ops, size_t lastGroupSize = 1) {
    const size_t numSingle = ops.size() - lastGroupSize;
    std::vector<MultiUpdateIO> multiUpdates;
    multiUpdates.reserve(numSingle + 1);
    for (size_t i = 0; i < numSingle; i++) multiUpdates.push_back(client().createMultiUpdateIO({&ops[i], 1}));
    multiUpdates.push_back(client().createMultiUpdateIO({&ops[numSingle], lastGroupSize}));
    WriteOptions options;
    options.set_coalesceMultiUpdates(true);
    folly::coro::blockingWait(client().batchMultiUpdate(multiUpdates, flat::UserInfo(), options));
  }

  std::vector<uint8_t> data_ = std::vector<uint8_t>(64, 0x5a);
};

// An error that is retried until the timeout must not hold up the other multi updates of the chain.
TEST_F(TestCombinedMultiUpdate, RetriedErrorDoesNotBlockOthers) {
  // Reject the allocation of new chunks. Inline chunks need no allocation. The check worker would allow it again, so
  // stop the workers first. They may have allocated space for the standard sizes, so write a chunk of another size.
  for (auto &server : storageServers_) {
    auto &components = StorageServerHelper::components(*server);
    ASSERT_OK(components.checkWorker.stopAndJoin());
    ASSERT_OK(components.allocateWorker.stopAndJoin());
    for (auto &engine : components.storageTargets.engines()) engine->set_allow_to_allocate(false);
  }
  std::vector<uint8_t> chunk(100_KB, 0x5a);
  auto registered = client().registerIOBuffer(chunk.data(), chunk.size());
  ASSERT_OK(registered);

  // Requests with and without RDMA data are not combined, so the small writes use the registered buffer too.
  // In a group of two, the head reports the first op as aborted and the error on the second one.
  for (uint32_t groupSize : {1, 2}) {
    SCOPED_TRACE(groupSize);
    std::vector<UpdateOp> ops;
    for (uint32_t i = 0; i < 3 + groupSize; i++) {
      ops.push_back(inlineWrite(100 * groupSize + i, chunk.data(), &*registered));
    }
    ops.push_back(client().createWriteUpdate(firstChainId_,
                                             ChunkId(2, 0),
                                             0,
                                             chunk.size(),
                                             setupConfig_.chunk_size(),
                                             chunk.data(),
                                             &*registered,
                                             UpdateFlags::ExactChunkSize));
    execute(ops, groupSize);
    for (uint32_t i = 0; i < 4; i++) EXPECT_TRUE(ops[i].success()) << ops[i].status().describe();
    EXPECT_FALSE(ops.back().success());
  }
}

// The multi updates of one chain share a request, and each call is counted once in the metrics.
TEST_F(TestCombinedMultiUpdate, OneRequestForEachChain) {
  auto collect = [](monitor::DistributionRecorder &recorder) {
    std::vector<monitor::Sample> samples;
    recorder.collectAndClean(samples, false);
    std::pair<double, double> countAndSum;
    for (const auto &sample : samples) {
      countAndSum.first += sample.dist().cnt;
      countAndSum.second += sample.dist().sum;
    }
    return countAndSum;
  };
  // The first write sets up the connection.
  std::vector<UpdateOp> writes;
  writes.push_back(inlineWrite(4));
  execute(writes);
  ASSERT_TRUE(writes[0].success()) << writes[0].status().describe();
  writes.clear();
  for (uint32_t i = 0; i < 4; i++) writes.push_back(inlineWrite(i));
  collect(requests_per_user_call);
  collect(ops_per_user_call);
  execute(writes);
  for (auto &write : writes) ASSERT_TRUE(write.success()) << write.status().describe();
  EXPECT_EQ(collect(requests_per_user_call), std::pair(1.0, 1.0));
  EXPECT_EQ(collect(ops_per_user_call), std::pair(1.0, 4.0));
}

// The successor rejects one removal, because only that replica has seen a later access.
TEST_F(TestCombinedMultiUpdate, RejectionBySuccessorFailsOneUpdate) {
  std::vector<UpdateOp> writes;
  for (uint32_t i = 0; i < 4; i++) writes.push_back(inlineWrite(i));
  execute(writes);
  for (auto &write : writes) ASSERT_TRUE(write.success()) << write.status().describe();

  std::this_thread::sleep_for(std::chrono::milliseconds(2100));  // access timestamps have second granularity
  const uint64_t bound = UtcClock::now().toSeconds() - 1;
  std::vector<uint8_t> out(data_.size());
  auto read = client().createReadIO(firstChainId_, ChunkId(1, 2), 0, out.size(), out.data(), nullptr);
  read.readFlags = ReadFlags::UPDATE_ACCESS_TS_PRIMARY;
  ReadOptions readOptions;
  readOptions.targetSelection().set_mode(TargetSelectionMode::TailTarget);
  folly::coro::blockingWait(client().batchRead({&read, 1}, flat::UserInfo(), readOptions));
  ASSERT_TRUE(read.success()) << read.status().describe();

  std::vector<UpdateOp> removes;
  for (uint32_t i = 0; i < 4; i++) {
    removes.push_back(client().createRemoveUpdate(firstChainId_, ChunkId(1, i), {}, "tag", (bound << 32) | bound));
  }
  execute(removes);
  for (uint32_t i = 0; i < 4; i++) {
    SCOPED_TRACE(i);
    EXPECT_EQ(removes[i].statusCode(), i == 2 ? StorageClientCode::kChunkAccessTimestampMismatch : StatusCode::kOK);
  }
}

}  // namespace
}  // namespace hf3fs::storage::client
