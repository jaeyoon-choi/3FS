#include <gtest/gtest.h>

#include "fuse/WriteErrors.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::test {
namespace {

using fuse::WriteErrors;

const Status kNoSpace(StorageClientCode::kNoSpace, "no space");
const Status kTimeout(RPCCode::kTimeout, "timeout");

TEST(TestFuseWriteErrors, HandleWithoutFailureReportsNothing) {
  WriteErrors errors;
  WriteErrors::Cursor handle = errors.open();
  ASSERT_OK(errors.peek(handle));
  ASSERT_OK(errors.take(handle));
}

TEST(TestFuseWriteErrors, FlushReportsWithoutConsuming) {
  WriteErrors errors;
  auto handle = errors.open();
  errors.record(kNoSpace);
  // A forked child closes its copy of the descriptor first, which nobody checks.
  ASSERT_ERROR(errors.peek(handle), StorageClientCode::kNoSpace);
  // The writer still gets the failure, from close or from fsync.
  ASSERT_ERROR(errors.peek(handle), StorageClientCode::kNoSpace);
  ASSERT_ERROR(errors.take(handle), StorageClientCode::kNoSpace);
}

TEST(TestFuseWriteErrors, FsyncReportsOnce) {
  WriteErrors errors;
  auto handle = errors.open();
  errors.record(kNoSpace);
  ASSERT_ERROR(errors.take(handle), StorageClientCode::kNoSpace);
  ASSERT_OK(errors.take(handle));
  ASSERT_OK(errors.peek(handle));

  errors.record(kTimeout);
  ASSERT_ERROR(errors.take(handle), RPCCode::kTimeout);
}

TEST(TestFuseWriteErrors, EveryOpenHandleReports) {
  WriteErrors errors;
  auto first = errors.open();
  auto second = errors.open();
  errors.record(kNoSpace);
  ASSERT_ERROR(errors.take(first), StorageClientCode::kNoSpace);
  ASSERT_ERROR(errors.take(second), StorageClientCode::kNoSpace);
}

TEST(TestFuseWriteErrors, LaterOpenDoesNotReportEarlierFailure) {
  WriteErrors errors;
  errors.record(kNoSpace);
  auto handle = errors.open();
  ASSERT_OK(errors.peek(handle));
  ASSERT_OK(errors.take(handle));
}

}  // namespace
}  // namespace hf3fs::test
