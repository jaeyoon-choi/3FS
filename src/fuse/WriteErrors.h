#pragma once

#include <cstdint>
#include <mutex>

#include "common/utils/Result.h"

namespace hf3fs::fuse {

// Failed flushes of an inode's write buffer that dropped acknowledged data. The error reply goes to the request that
// ran the flush, which can be a write through another handle or a truncate. So fsync of every handle open at that time
// reports the failure too, like the kernel does for its page cache (errseq_t). Here close reports it as well.
class WriteErrors {
 public:
  // The failures one open handle has reported.
  class Cursor {
    friend class WriteErrors;
    uint64_t reported = 0;
  };

  void record(Status error) {
    std::lock_guard lock(mutex_);
    ++failures_;
    last_ = std::move(error);
  }

  // The cursor of a new handle, which does not report earlier failures.
  Cursor open() const {
    std::lock_guard lock(mutex_);
    Cursor cursor;
    cursor.reported = failures_;
    return cursor;
  }

  // For close: the handle still reports the failure later, since a forked child may be the one closing it.
  Result<Void> peek(const Cursor &cursor) const {
    std::lock_guard lock(mutex_);
    if (cursor.reported == failures_) return Void{};
    return makeError(last_);
  }

  // For fsync: the handle reports each failure once.
  Result<Void> take(Cursor &cursor) {
    std::lock_guard lock(mutex_);
    if (cursor.reported == failures_) return Void{};
    cursor.reported = failures_;
    return makeError(last_);
  }

 private:
  mutable std::mutex mutex_;  // also guards the cursors
  uint64_t failures_ = 0;
  Status last_{StatusCode::kOK};
};

}  // namespace hf3fs::fuse
