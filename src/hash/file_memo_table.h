// SPDX-FileCopyrightText: 2026 Unto Labs
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>

namespace vcache::hash::file_memo {

inline constexpr char kTableName[] = "table-v3";
inline constexpr uint32_t kTableVersion = 3;
inline constexpr size_t kHeaderBytes = 4096;
inline constexpr size_t kSlotCount = 16384;
inline constexpr size_t kProbeCount = 32;
inline constexpr uint32_t kEmpty = 0;
inline constexpr uint32_t kWriting = 1;
inline constexpr uint32_t kCommitted = 2;

// The memo key's digest covers the path, and path_check holds eight more bytes
// of that key, so a slot matches the path too. The device is 0 on overlayfs and
// FUSE, which take a new device number on every mount (file_memo.cc).
struct FileIdentity {
  uint64_t path_check = 0;
  uint64_t device = 0;
  uint64_t inode = 0;
  uint64_t size = 0;
  int64_t mtime_ns = 0;
  int64_t ctime_ns = 0;

  bool operator==(const FileIdentity&) const = default;
};

struct TableHeader {
  char magic[8];
  uint32_t version;
  uint32_t byte_order;
  uint32_t header_bytes;
  uint32_t slot_bytes;
  uint32_t slot_count;
  uint32_t reserved;
};

struct alignas(64) TableSlot {
  uint32_t state;
  uint32_t reserved;
  FileIdentity identity;
  char digest[64];
  char checksum[64];
};

static_assert(sizeof(FileIdentity) == 48);
static_assert(sizeof(TableHeader) == 32);
static_assert(sizeof(TableSlot) == 192);
static_assert(offsetof(TableSlot, digest) == offsetof(TableSlot, identity) + sizeof(FileIdentity));
inline constexpr size_t kTableBytes = kHeaderBytes + sizeof(TableSlot) * kSlotCount;
inline constexpr TableHeader kHeader{
    {'V', 'C', 'M', 'E', 'M', 'O', '\r', '\n'}, kTableVersion, 0x01020304,
    kHeaderBytes, sizeof(TableSlot), kSlotCount, 0};

}  // namespace vcache::hash::file_memo
