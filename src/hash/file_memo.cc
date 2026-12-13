// SPDX-FileCopyrightText: 2026 Unto Labs
// SPDX-License-Identifier: Apache-2.0
#include "hash/file_memo.h"

#include <sys/stat.h>
#if defined(__linux__)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/vfs.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <memory>
#include <string_view>

#include "hash/file_memo_table.h"
#include "hash/hasher.h"
#include "util/fs.h"
#include "util/str.h"

namespace vcache::hash {
namespace {

// A writer can still change a file within the granularity of its timestamps
// without moving them, so a file touched this recently is hashed but not
// memoised; a later lookup memoises it once it has settled.
constexpr int64_t kUnsettledWindowNs = 2'000'000'000;

int64_t ToNs(const struct timespec& ts) {
  return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + static_cast<int64_t>(ts.tv_nsec);
}

using file_memo::FileIdentity;

// Every identity field but the path, which only the memo key holds.
std::optional<FileIdentity> StatIdentity(const std::string& absolute_path) {
  struct stat st;
  if (::stat(absolute_path.c_str(), &st) != 0) return std::nullopt;
  FileIdentity id;
  id.inode = static_cast<uint64_t>(st.st_ino);
  id.size = static_cast<uint64_t>(st.st_size);
#if defined(__APPLE__)
  id.mtime_ns = ToNs(st.st_mtimespec);
  id.ctime_ns = ToNs(st.st_ctimespec);
#else
  id.mtime_ns = ToNs(st.st_mtim);
  id.ctime_ns = ToNs(st.st_ctim);
#endif
  return id;
}

struct MemoKey {
  unsigned char bytes[kDigestLen];

  std::string Hex() const { return util::HexEncode(bytes, kDigestLen); }

  // Bytes 8-15; the slot's bucket comes from bytes 0-3.
  uint64_t PathCheck() const {
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i) value |= static_cast<uint64_t>(bytes[8 + i]) << (8 * i);
    return value;
  }
};

// The digest of what Hasher::UpdateDelimited("file-digest-memo-v2"),
// UpdateDelimited(absolute_path) and an UpdateU64 per stat field would feed,
// built in one buffer: a manifest lookup computes one per header.
MemoKey MemoKeyFor(std::string_view absolute_path, const FileIdentity& id) {
  static constexpr std::string_view kTag = "file-digest-memo-v2";
  static constexpr size_t kFixedBytes = 8 + kTag.size() + 8 + 4 * 8;
  static constexpr size_t kStackPathBytes = 512;
  char stack_record[kFixedBytes + kStackPathBytes];
  std::string heap_record;
  char* record = stack_record;
  if (absolute_path.size() > kStackPathBytes) {
    heap_record.resize(kFixedBytes + absolute_path.size());
    record = heap_record.data();
  }
  size_t length = 0;
  const auto append_u64 = [&](uint64_t value) {
    for (int i = 0; i < 8; ++i) record[length++] = static_cast<char>(value >> (8 * i));
  };
  const auto append_delimited = [&](std::string_view text) {
    append_u64(text.size());
    std::memcpy(record + length, text.data(), text.size());
    length += text.size();
  };
  append_delimited(kTag);
  append_delimited(absolute_path);
  append_u64(id.inode);
  append_u64(id.size);
  append_u64(static_cast<uint64_t>(id.mtime_ns));
  append_u64(static_cast<uint64_t>(id.ctime_ns));
  MemoKey key;
  HashBytes(std::string_view(record, length), key.bytes);
  return key;
}

bool IsDigest(std::string_view digest) {
  return digest.size() == kDigestHexLen &&
         std::all_of(digest.begin(), digest.end(), [](char value) {
           return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
         });
}

class DigestTable {
 public:
  explicit DigestTable(const std::string& memo_dir) {
#if defined(__linux__)
    using namespace file_memo;
    if (!__atomic_always_lock_free(sizeof(uint32_t), nullptr)) return;
    if (!util::MakeDirs(memo_dir)) return;
    const std::string path = memo_dir + "/" + kTableName;
    bool created = false;
    int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_CREAT | O_EXCL, 0600);
    if (fd >= 0) {
      created = true;
    } else if (errno == EEXIST) {
      fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    }
    if (fd < 0) return;
    struct stat stat_buffer {};
    struct statfs filesystem {};
    // Shared-memory atomics are only used on local filesystems with coherent mappings.
    bool supported = ::fstatfs(fd, &filesystem) == 0 &&
        (filesystem.f_type == 0xef53 || filesystem.f_type == 0x58465342 ||
         filesystem.f_type == 0x9123683e || filesystem.f_type == 0x01021994);
    if (created && supported) {
      int allocation_error;
      do {
        allocation_error = ::posix_fallocate(fd, 0, kTableBytes);
      } while (allocation_error == EINTR);
      if (allocation_error != 0 ||
          ::pwrite(fd, &kHeader, sizeof(kHeader), 0) != sizeof(kHeader)) supported = false;
    }
    TableHeader header {};
    if (supported && ::fstat(fd, &stat_buffer) == 0 && S_ISREG(stat_buffer.st_mode) &&
        stat_buffer.st_size == kTableBytes &&
        ::pread(fd, &header, sizeof(header), 0) == sizeof(header) &&
        std::memcmp(&header, &kHeader, sizeof(header)) == 0) {
      void* mapping = ::mmap(nullptr, kTableBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      if (mapping != MAP_FAILED) mapping_ = static_cast<char*>(mapping);
    }
    ::close(fd);
#endif
  }

  ~DigestTable() {
#if defined(__linux__)
    if (mapping_) ::munmap(mapping_, file_memo::kTableBytes);
#endif
  }

  bool Available() const {
    return mapping_ && std::memcmp(mapping_, &file_memo::kHeader,
                                   sizeof(file_memo::kHeader)) == 0;
  }

  std::optional<std::string> Lookup(const FileIdentity& identity, const MemoKey& key) {
#if defined(__linux__)
    using namespace file_memo;
    if (!Available()) return std::nullopt;
    for (size_t probe = 0; probe < kProbeCount; ++probe) {
      const TableSlot& slot = Slot(key, probe);
      if (__atomic_load_n(&slot.state, __ATOMIC_ACQUIRE) != kCommitted) continue;
      if (slot.identity != identity) continue;
      // Store can replace a committed slot while this reads it. The checksum
      // is verified on one copy, and that copy's digest is the answer: a copy
      // torn between two payloads fails its checksum and reads as a miss.
      TableSlot copy;
      std::memcpy(&copy, &slot, sizeof(copy));
      if (copy.identity != identity) continue;
      const std::string_view digest(copy.digest, kDigestHexLen);
      if (IsDigest(digest) && ChecksumMatches(copy)) return std::string(digest);
    }
#endif
    return std::nullopt;
  }

  bool Store(const FileIdentity& identity, const MemoKey& key, const std::string& digest) {
#if defined(__linux__)
    using namespace file_memo;
    if (!Available()) return false;
    for (size_t probe = 0; probe < kProbeCount; ++probe) {
      TableSlot& slot = Slot(key, probe);
      uint32_t expected = kEmpty;
      if (!__atomic_compare_exchange_n(&slot.state, &expected, kWriting, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
      Publish(&slot, identity, digest);
      return true;
    }
    // A full window replaces one committed slot, chosen by the key so that keys
    // sharing a window spread their replacements. Without it, identities that
    // die, such as every regenerated header's, fill the table for good, and
    // each later lookup falls back to a memo file.
    TableSlot& victim = Slot(key, key.bytes[4] % kProbeCount);
    uint32_t expected = kCommitted;
    if (!__atomic_compare_exchange_n(&victim.state, &expected, kWriting, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      return false;
    }
    Publish(&victim, identity, digest);
    return true;
#else
    return false;
#endif
  }

 private:
  // `slot` is in the writing state, claimed by this process.
  static void Publish(file_memo::TableSlot* slot, const FileIdentity& identity,
                      const std::string& digest) {
    slot->identity = identity;
    std::memcpy(slot->digest, digest.data(), kDigestHexLen);
    const std::string checksum = Checksum(*slot);
    std::memcpy(slot->checksum, checksum.data(), kDigestHexLen);
    __atomic_store_n(&slot->state, file_memo::kCommitted, __ATOMIC_RELEASE);
  }

  // The identity and the digest are adjacent in a slot (file_memo_table.h
  // asserts it), so one buffer covers both.
  static std::string_view ChecksummedBytes(const file_memo::TableSlot& slot) {
    return std::string_view(reinterpret_cast<const char*>(&slot.identity),
                            sizeof(slot.identity) + sizeof(slot.digest));
  }

  static std::string Checksum(const file_memo::TableSlot& slot) {
    return HashString(ChecksummedBytes(slot));
  }

  static bool ChecksumMatches(const file_memo::TableSlot& slot) {
    unsigned char checksum[kDigestLen];
    HashBytes(ChecksummedBytes(slot), checksum);
    static constexpr char kDigits[] = "0123456789abcdef";
    for (size_t i = 0; i < kDigestLen; ++i) {
      if (slot.checksum[2 * i] != kDigits[checksum[i] >> 4] ||
          slot.checksum[2 * i + 1] != kDigits[checksum[i] & 0x0f]) {
        return false;
      }
    }
    return true;
  }

  // The key's first four bytes: the first eight digits of its hex form.
  file_memo::TableSlot& Slot(const MemoKey& key, size_t probe) {
    const uint32_t bucket = (static_cast<uint32_t>(key.bytes[0]) << 24) |
                            (static_cast<uint32_t>(key.bytes[1]) << 16) |
                            (static_cast<uint32_t>(key.bytes[2]) << 8) |
                            static_cast<uint32_t>(key.bytes[3]);
    auto* slots = reinterpret_cast<file_memo::TableSlot*>(mapping_ + file_memo::kHeaderBytes);
    return slots[(bucket + probe) % file_memo::kSlotCount];
  }

  char* mapping_ = nullptr;
};

DigestTable& TableFor(const std::string& memo_dir) {
  // One mapping per thread bounds address space even when a process visits many stores.
  thread_local std::string current_dir;
  thread_local std::unique_ptr<DigestTable> table;
  if (table && !memo_dir.empty() && memo_dir.front() == '/' && memo_dir == current_dir) {
    return *table;
  }
  const std::string directory = !memo_dir.empty() && memo_dir.front() == '/'
      ? memo_dir : util::CurrentDir() + "/" + memo_dir;
  if (!table || current_dir != directory) {
    table = std::make_unique<DigestTable>(directory);
    current_dir = directory;
  }
  return *table;
}

}  // namespace

std::string FileDigestMemoDir(const std::string& cache_dir) { return cache_dir + "/filehash"; }

std::optional<std::string> HashFileMemoized(const std::string& path,
                                            const std::string& memo_dir) {
  return HashFileMemoizedAt(path, memo_dir, util::NowUnixNs());
}

std::optional<std::string> HashFileMemoizedAt(const std::string& path,
                                              const std::string& memo_dir,
                                              int64_t now_unix_ns) {
  // The identity names the file by path instead of device, so a relative path
  // is keyed by the absolute path it resolves to: from another directory the
  // same spelling is another file.
  std::string joined_path;
  if (path.empty() || path.front() != '/') {
    const std::string cwd = util::CurrentDir();
    if (path.empty() || cwd.empty()) return HashFile(path);
    joined_path = cwd + "/" + path;
  }
  const std::string& absolute_path = joined_path.empty() ? path : joined_path;
  std::optional<FileIdentity> before = StatIdentity(absolute_path);
  if (!before) return HashFile(absolute_path);

  const bool settled = now_unix_ns - before->mtime_ns >= kUnsettledWindowNs &&
                       now_unix_ns - before->ctime_ns >= kUnsettledWindowNs;
  if (!settled) return HashFile(absolute_path);

  const MemoKey key = MemoKeyFor(absolute_path, *before);
  before->path_check = key.PathCheck();
  DigestTable& table = TableFor(memo_dir);
  if (auto cached = table.Lookup(*before, key)) return cached;
  const std::string memo_path = memo_dir + "/" + key.Hex();
  if (auto cached = util::ReadFile(memo_path)) {
    // Written without fsync, so a crash can leave it empty or, on some
    // filesystems, full of NULs; anything but a whole hex digest is a miss.
    if (IsDigest(*cached)) {
      table.Store(*before, key, *cached);
      return *cached;
    }
  }

  auto digest = HashFile(absolute_path);
  if (!digest) return std::nullopt;

  // A path renamed onto, or a file rewritten, while it was being hashed would
  // otherwise store the new contents' digest under the old identity.
  std::optional<FileIdentity> after = StatIdentity(absolute_path);
  if (after) after->path_check = before->path_check;
  if (after == before && !table.Store(*before, key, *digest)) {
    // Not durable: losing a memo costs one re-hash, while an fsync per header
    // would land on the first lookup after every checkout.
    util::WriteFileAtomic(memo_path, *digest, /*durable=*/false);
  }
  return digest;
}

size_t PruneFileDigestMemos(const std::string& cache_dir, int64_t max_age_seconds) {
  const std::string dir = FileDigestMemoDir(cache_dir);
  if (!util::IsDirectory(dir)) return 0;
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  size_t removed = 0;
  for (const util::FileEntry& entry : util::ListFilesRecursive(dir)) {
    if (now - entry.lru_time > max_age_seconds && util::RemoveFile(entry.path)) ++removed;
  }
  return removed;
}

}  // namespace vcache::hash
