// SPDX-FileCopyrightText: 2026 Unto Labs
// SPDX-License-Identifier: Apache-2.0
#include "hash/file_memo.h"

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/mman.h>
#include <sys/vfs.h>
#endif

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <map>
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

// What a file's identity can rest on, by the filesystem it is on.
enum class IdentityPolicy {
  // Device numbers are stable: the device is part of the identity.
  kDevice,
  // overlayfs and FUSE (podman's fuse-overlayfs) take an anonymous device
  // number per mount, so a container's system headers had a new one in every
  // build; the path, which the key always holds, stands in for it there.
  kPath,
  // Read-only images (squashfs, erofs, iso9660, cramfs, romfs) store their
  // timestamps, and two images built reproducibly can hold different bytes
  // under the same inode, size and times. Their files are hashed in full.
  kNever,
};

// By the statfs(2) f_type of the file's filesystem.
IdentityPolicy PolicyForMagic(uint32_t filesystem_magic) {
  switch (filesystem_magic) {
    case 0x794c7630:  // overlayfs
    case 0x65735546:  // FUSE
      return IdentityPolicy::kPath;
    case 0x73717368:  // squashfs
    case 0xe0f5e1e2:  // erofs
    case 0x9660:      // iso9660
    case 0x28cd3d45:  // cramfs
    case 0x453dcd28:  // cramfs, other byte order
    case 0x7275:      // romfs
      return IdentityPolicy::kNever;
    default:
      return IdentityPolicy::kDevice;
  }
}

IdentityPolicy PolicyForFilesystem([[maybe_unused]] int fd, [[maybe_unused]] dev_t device) {
#if defined(__linux__)
  thread_local std::map<dev_t, IdentityPolicy> known;
  if (const auto it = known.find(device); it != known.end()) return it->second;
  struct statfs filesystem {};
  if (::fstatfs(fd, &filesystem) != 0) return IdentityPolicy::kNever;
  const IdentityPolicy policy = PolicyForMagic(static_cast<uint32_t>(filesystem.f_type));
  known.emplace(device, policy);
  return policy;
#else
  return IdentityPolicy::kDevice;
#endif
}

// Every identity field but the path, which only the memo key holds.
FileIdentity IdentityOf(const struct stat& st, IdentityPolicy policy) {
  FileIdentity id;
  id.device = policy == IdentityPolicy::kDevice ? static_cast<uint64_t>(st.st_dev) : 0;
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

// The same, of the file open on `fd`.
std::optional<FileIdentity> DescriptorIdentity(int fd, IdentityPolicy policy) {
  struct stat st;
  if (::fstat(fd, &st) != 0) return std::nullopt;
  return IdentityOf(st, policy);
}

// A memo file's contents: opened without blocking and read only if it is a
// regular file, so a FIFO planted in the memo directory cannot hang a lookup.
std::optional<std::string> ReadMemoFile(const std::string& path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
  if (fd < 0) return std::nullopt;
  struct stat st;
  std::optional<std::string> contents;
  char buffer[kDigestHexLen + 1];
  if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
    const ssize_t n = ::read(fd, buffer, sizeof(buffer));
    if (n >= 0) contents = std::string(buffer, static_cast<size_t>(n));
  }
  ::close(fd);
  return contents;
}

// Set once at startup by a read-only process: memos are read, never written.
bool memo_read_only = false;

void (*memo_test_phase)(const char* phase) = nullptr;

void TestPhase(const char* phase) {
  if (memo_test_phase != nullptr) memo_test_phase(phase);
}

// Writing a file past RLIMIT_FSIZE raises SIGXFSZ, whose default action kills
// the process: a link run under `ulimit -f` must not die creating a memo.
bool FileSizeLimitAllows(uint64_t bytes) {
  struct rlimit limit {};
  if (::getrlimit(RLIMIT_FSIZE, &limit) != 0) return false;
  return limit.rlim_cur == RLIM_INFINITY || static_cast<uint64_t>(limit.rlim_cur) >= bytes;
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

// The digest of what Hasher::UpdateDelimited("file-digest-memo-v3"),
// UpdateDelimited(absolute_path) and an UpdateU64 per stat field would feed,
// built in one buffer: a manifest lookup computes one per header.
MemoKey MemoKeyFor(std::string_view absolute_path, const FileIdentity& id) {
  static constexpr std::string_view kTag = "file-digest-memo-v3";
  static constexpr size_t kFixedBytes = 8 + kTag.size() + 8 + 5 * 8;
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
  append_u64(id.device);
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
    writable_ = !memo_read_only;
    const std::string path = memo_dir + "/" + kTableName;
    bool created = false;
    int fd = -1;
    if (writable_ && FileSizeLimitAllows(kTableBytes) && util::MakeDirs(memo_dir)) {
      fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_CREAT | O_EXCL,
                  0600);
      if (fd >= 0) created = true;
    }
    if (fd < 0) {
      // Nonblocking: a FIFO in the table's place must not hang the open; the
      // regular-file check below then refuses it.
      fd = ::open(path.c_str(),
                  (writable_ ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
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
      void* mapping = ::mmap(nullptr, kTableBytes, writable_ ? PROT_READ | PROT_WRITE : PROT_READ,
                             MAP_SHARED, fd, 0);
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
    if (!Available() || !writable_) return false;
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
  bool writable_ = false;
};

DigestTable& TableFor(const std::string& memo_dir) {
  // One mapping per thread bounds address space even when a process visits many stores.
  thread_local std::string current_dir;
  thread_local bool current_read_only = false;
  thread_local std::unique_ptr<DigestTable> table;
  if (table && current_read_only == memo_read_only && !memo_dir.empty() &&
      memo_dir.front() == '/' && memo_dir == current_dir) {
    return *table;
  }
  const std::string directory = !memo_dir.empty() && memo_dir.front() == '/'
      ? memo_dir : util::CurrentDir() + "/" + memo_dir;
  if (!table || current_dir != directory || current_read_only != memo_read_only) {
    table = std::make_unique<DigestTable>(directory);
    current_dir = directory;
    current_read_only = memo_read_only;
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
  // The file is opened once, by the path as given, and the identity, the hash
  // and the permission to read all come from that one descriptor. Statting the
  // path and hashing it apart could pair one file's identity with another's
  // bytes if a symlink on the path moved between them, and a memo answered
  // without an open would hide a read the caller's tool is now refused.
  // Nonblocking, so a FIFO with no writer cannot hang the open; only a regular
  // file is read, so a FIFO's or a device's bytes are never consumed.
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
  if (fd < 0) return std::nullopt;
  struct DescriptorGuard {
    int fd;
    ~DescriptorGuard() {
      const int saved_errno = errno;
      ::close(fd);
      errno = saved_errno;
    }
  } guard{fd};
  struct stat opened {};
  if (::fstat(fd, &opened) != 0) return std::nullopt;
  if (!S_ISREG(opened.st_mode)) {
    errno = S_ISDIR(opened.st_mode) ? EISDIR : EINVAL;
    return std::nullopt;
  }
  const auto hash_descriptor = [fd]() -> std::optional<std::string> {
    Hasher hasher;
    if (!hasher.UpdateDescriptor(fd)) return std::nullopt;
    return hasher.Hex();
  };

  // The memo is keyed by path, and a relative path by the absolute path it
  // resolves to: from another directory the same spelling is another file.
  std::string joined_path;
  if (path.empty() || path.front() != '/') {
    const std::string cwd = util::CurrentDir();
    if (cwd.empty()) return hash_descriptor();
    joined_path = cwd + "/" + path;
  }
  const std::string& absolute_path = joined_path.empty() ? path : joined_path;
  const IdentityPolicy policy = PolicyForFilesystem(fd, opened.st_dev);
  if (policy == IdentityPolicy::kNever) return hash_descriptor();
  std::optional<FileIdentity> before = IdentityOf(opened, policy);

  const bool settled = now_unix_ns - before->mtime_ns >= kUnsettledWindowNs &&
                       now_unix_ns - before->ctime_ns >= kUnsettledWindowNs;
  if (!settled) return hash_descriptor();

  const MemoKey key = MemoKeyFor(absolute_path, *before);
  before->path_check = key.PathCheck();
  DigestTable& table = TableFor(memo_dir);
  if (auto cached = table.Lookup(*before, key)) return cached;
  const std::string memo_path = memo_dir + "/" + key.Hex();
  if (auto cached = ReadMemoFile(memo_path)) {
    // Written without fsync, so a crash can leave it empty or, on some
    // filesystems, full of NULs; anything but a whole hex digest is a miss.
    if (IsDigest(*cached)) {
      table.Store(*before, key, *cached);
      return *cached;
    }
  }

  TestPhase("identified");
  auto digest = hash_descriptor();
  if (!digest) return std::nullopt;
  TestPhase("hashed");

  // A file rewritten while it was being hashed would otherwise store the new
  // contents' digest under the old identity.
  std::optional<FileIdentity> after = DescriptorIdentity(fd, policy);
  if (after) after->path_check = before->path_check;
  if (after == before && !memo_read_only && !table.Store(*before, key, *digest) &&
      FileSizeLimitAllows(kDigestHexLen)) {
    // Not durable: losing a memo costs one re-hash, while an fsync per header
    // would land on the first lookup after every checkout.
    util::WriteFileAtomic(memo_path, *digest, /*durable=*/false);
  }
  return digest;
}

void SetFileDigestMemoReadOnly(bool read_only) { memo_read_only = read_only; }

namespace testing {
void SetFileDigestMemoPhaseHook(void (*hook)(const char* phase)) { memo_test_phase = hook; }

std::string FileDigestMemoIdentityFor(uint32_t filesystem_magic) {
  switch (PolicyForMagic(filesystem_magic)) {
    case IdentityPolicy::kDevice: return "device";
    case IdentityPolicy::kPath: return "path";
    case IdentityPolicy::kNever: return "none";
  }
  return "";
}
}  // namespace testing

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
