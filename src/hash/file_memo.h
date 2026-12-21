// SPDX-FileCopyrightText: 2026 Unto Labs
// SPDX-License-Identifier: Apache-2.0
// File digests memoised by file identity, the way ccache's inode cache works.
//
// A rustc lookup hashes every --extern, and those are rlibs and rmetas of
// hundreds of megabytes that rarely change between builds. Hashing them in full
// on every lookup dominated the cost of a hit, so their digests are remembered
// under <cache_dir>/filehash, keyed by the file's path and what stat(2) says
// about it.
// Supported local Linux filesystems share a bounded mapped table; other cases
// retain individual memo files. See docs/file-digest-table.md for the protocol.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace vcache::hash {

std::string FileDigestMemoDir(const std::string& cache_dir);

// Same answer as HashFile, read from `memo_dir` when the file's absolute path,
// device (except on overlayfs and FUSE), inode, size, mtime and ctime match a
// memo written earlier. The file is opened for reading either way, without
// blocking, and only a regular file is hashed. On failure errno says why:
// ENOENT or ENOTDIR for a path that is not there, EISDIR for a directory,
// EINVAL for any other file that is not regular (a FIFO, a device, a socket).
std::optional<std::string> HashFileMemoized(const std::string& path,
                                            const std::string& memo_dir);

// HashFileMemoized with the clock passed in, so a test can treat a file it has
// just written as settled.
std::optional<std::string> HashFileMemoizedAt(const std::string& path,
                                              const std::string& memo_dir,
                                              int64_t now_unix_ns);

// A read-only process (VCACHE_READONLY) reads memos and never writes one, nor
// creates the memo directory or table.
void SetFileDigestMemoReadOnly(bool read_only);

namespace testing {
// Called with "identified" before a file is hashed for its memo, and "hashed"
// after; tests move files between the two.
void SetFileDigestMemoPhaseHook(void (*hook)(const char* phase));
// What identifies a file on the filesystem with this statfs(2) f_type: "device"
// (and path), "path" alone, or "none" (never memoised).
std::string FileDigestMemoIdentityFor(uint32_t filesystem_magic);
}  // namespace testing

// Removes memos not rewritten for `max_age_seconds` and returns how many it
// removed. A memo is never refreshed on read, so a live one is rewritten from
// a full hash once per that period.
size_t PruneFileDigestMemos(const std::string& cache_dir, int64_t max_age_seconds);

}  // namespace vcache::hash
