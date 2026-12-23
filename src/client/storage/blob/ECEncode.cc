#include "client/storage/blob/ECEncode.h"

#include <algorithm>
#include <cstring>
#include <folly/hash/Checksum.h>
#include <folly/logging/xlog.h>

#include "common/utils/Crc32c.h"
#include "common/utils/StatusCode.h"
#include "erasure_coding/IsalErasureCodeHelper.h"

namespace hf3fs::storage::client::blob {

namespace {

// All fragments of one stripe fit in an L2 cache of 512 KiB. A multiple of 64 bytes keeps the ISA-L loops on full
// vectors.
constexpr uint32_t kEncodeStripeBytes = 384 * 1024;

uint32_t encodeStripeLength(uint32_t fragments) { return std::max(kEncodeStripeBytes / fragments / 64 * 64, 64U); }

void extendChecksum(ChecksumInfo &checksum, const uint8_t *data, size_t length) {
  switch (checksum.type) {
    case ChecksumType::NONE:
      break;
    case ChecksumType::CRC32C:
      checksum.value = ~crc32c::extend(~checksum.value, data, length);
      break;
    case ChecksumType::CRC32:
      checksum.value = folly::crc32(data, length, checksum.value);
      break;
  }
}

}  // namespace

Result<std::vector<std::pair<net::RDMABuf, ChecksumInfo>>> encodeFragments(const EncodingArgs &args,
                                                                           uint64_t length,
                                                                           net::RDMABuf &buffer,
                                                                           std::vector<net::RDMABuf> parityBufs,
                                                                           ChecksumType checksumType) {
  if (!erasure_coding::IsalErasureCodeHelper::supports(args.encodingType)) [[unlikely]] {
    return makeError(StorageClientCode::kInvalidArg,
                     fmt::format("unsupported encoding for ISA-L encode, args {}", args));
  }
  if (!args.dataFragments || !args.parityFragments) [[unlikely]] {
    return makeError(StorageClientCode::kInvalidArg, fmt::format("invalid encoding args {}", args));
  }
  uint32_t k = args.dataFragments;
  uint32_t m = args.parityFragments;
  if (parityBufs.size() < m) {
    return makeError(StatusCode::kInvalidArg, "no enough parity buffers");
  }
  uint32_t fragmentLength = erasure_coding::IsalErasureCodeHelper::calcBlockSize(length, k);
  uint64_t dataSize = static_cast<uint64_t>(fragmentLength) * k;
  XLOGF_IF(FATAL, dataSize < length, "BUG");

  // data: buffer[0, k * fragmentLength), zero-padded past `length` before ISA-L reads the
  // fragments; the fragment checksums (and Blob's verifyFragmentChecksums) cover the padding.
  if (!buffer || buffer.size() < dataSize) {
    return makeError(StatusCode::kInvalidArg, "no enough buffer");
  }
  memset(buffer.ptr() + length, 0, dataSize - length);

  std::vector<std::pair<net::RDMABuf, ChecksumInfo>> fragments;
  std::vector<uint8_t *> fragmentPtrs;
  fragments.reserve(k + m);
  fragmentPtrs.reserve(k + m);
  for (uint32_t i = 0; i < k; i++) {
    auto fragmentBuf = buffer.subrange(static_cast<uint64_t>(i) * fragmentLength, fragmentLength);
    XLOGF_IF(FATAL, !fragmentBuf, "BUG");
    fragments.emplace_back(std::move(fragmentBuf), ChecksumInfo{});
  }
  for (uint32_t i = 0; i < m; i++) {
    auto &parityBuf = parityBufs[i];
    XLOGF_IF(FATAL, !parityBuf || parityBuf.size() < fragmentLength, "BUG");
    if (parityBuf.size() != fragmentLength) [[unlikely]] {
      // e.g. a DMA pool buffer rounded up: the fragment (and its checksum) is fragmentLength
      parityBuf = parityBuf.subrange(0, fragmentLength);
    }
    fragments.emplace_back(std::move(parityBuf), ChecksumInfo{});
  }
  for (auto &fragment : fragments) {
    fragmentPtrs.push_back(fragment.first.ptr());
  }

  auto helper = erasure_coding::IsalErasureCodeHelper::getOrCreate(args);
  if (!helper) {
    XLOGF(ERR, "Failed to create ISA-L helper, args {}, error {}", args, helper.error());
    RETURN_ERROR(helper);
  }
  // ISA-L reads the data fragments and writes the parity fragments in place. Work on one stripe of all fragments at a
  // time, so that the checksums read the bytes while they are still in the CPU cache.
  for (auto &fragment : fragments) {
    fragment.second = ChecksumInfo::create(checksumType, std::string_view{});
  }
  std::vector<uint8_t *> stripePtrs(fragmentPtrs.size());
  const uint32_t stripeLength = encodeStripeLength(k + m);
  for (uint32_t offset = 0; offset < fragmentLength; offset += stripeLength) {
    const uint32_t size = std::min(stripeLength, fragmentLength - offset);
    for (size_t i = 0; i < fragmentPtrs.size(); i++) {
      stripePtrs[i] = fragmentPtrs[i] + offset;
    }
    auto result = (*helper)->encode(size, stripePtrs.data(), stripePtrs.data() + k);
    if (!result) {
      XLOGF(ERR, "Failed to encode ErasureCode, args {}, error {}", args, result.error());
      RETURN_ERROR(result);
    }
    for (size_t i = 0; i < fragments.size(); i++) {
      extendChecksum(fragments[i].second, stripePtrs[i], size);
    }
  }
  return fragments;
}

Result<std::vector<net::RDMABuf>> tailParityBufs(const EncodingArgs &args,
                                                 uint64_t length,
                                                 const net::RDMABuf &buffer) {
  if (!args.dataFragments || !args.parityFragments) [[unlikely]] {
    return makeError(StorageClientCode::kInvalidArg, fmt::format("invalid encoding args {}", args));
  }
  uint32_t k = args.dataFragments;
  uint32_t m = args.parityFragments;
  uint32_t fragmentLength = erasure_coding::IsalErasureCodeHelper::calcBlockSize(length, k);
  uint64_t dataSize = static_cast<uint64_t>(fragmentLength) * k;
  if (!buffer || buffer.size() < dataSize + static_cast<uint64_t>(fragmentLength) * m) {
    return makeError(StatusCode::kInvalidArg, "no enough buffer");
  }

  std::vector<net::RDMABuf> parityBufs;
  parityBufs.reserve(m);
  for (uint32_t i = 0; i < m; i++) {
    parityBufs.push_back(buffer.subrange(dataSize + static_cast<uint64_t>(i) * fragmentLength, fragmentLength));
  }
  return parityBufs;
}

ChecksumInfo dataChecksumFromFragments(std::span<const std::pair<net::RDMABuf, ChecksumInfo>> fragments,
                                       uint64_t length) {
  auto checksum = ChecksumInfo::create(fragments.front().second.type, std::string_view{});
  for (const auto &[buf, fragmentChecksum] : fragments) {
    if (length == 0) {
      break;
    }
    const auto size = std::min<uint64_t>(length, buf.size());
    // The checksum of a padded fragment covers the padding too, so it cannot be used here.
    auto part = size == buf.size() ? fragmentChecksum : ChecksumInfo::create(checksum.type, buf.ptr(), size);
    XLOGF_IF(FATAL, !checksum.combine(part, size), "BUG");
    length -= size;
  }
  return checksum;
}

}  // namespace hf3fs::storage::client::blob
