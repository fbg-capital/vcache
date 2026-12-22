// SPDX-FileCopyrightText: 2026 Unto Labs
// SPDX-License-Identifier: Apache-2.0
// Turning a tracer log into the two sets a link cache entry needs.
//
// The tracer is deliberately indiscriminate -- it reports every path the
// process tree touched. Most of that is noise for caching purposes: the output
// being written, temporary files, /proc, locale data. Classification is where
// the noise is dropped, and it is security-relevant as well as correctness-
// relevant: a path wrongly kept as an input makes entries invalidate for no
// reason, and a path wrongly dropped makes a hit unsound.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vcache::core {

struct LinkTrace {
  // Paths read, whose content is an input. Sorted and deduplicated.
  std::vector<std::string> inputs;

  // Paths probed and absent, whose continued absence is an input.
  std::vector<std::string> absent;

  // Executables that ran, whose content is part of the toolchain identity.
  std::vector<std::string> tools;

  // Directories found where a file or a directory was looked for, which must
  // stay directories: a plugin that finds one may choose another output than
  // one that finds nothing. Sorted and deduplicated.
  std::vector<std::string> dirs;

  // Paths one of `inputs` may be missing at after the link: the toolchain's own
  // intermediates (VanishablePaths). Sorted.
  std::vector<std::string> vanishable;

  // Directories a process listed, whose names are an input (ListingDigest):
  // clang's driver lists GCC's install directory to choose the newest one.
  // Sorted and deduplicated.
  std::vector<std::string> listed;

  // Why the trace cannot describe what the link read, or empty: an access the
  // tracer could not record as a path or an outcome (a U or Q record, or a
  // process without the handshake), or a record that names an output or
  // ignored state only once ".." is resolved, which through a symlink may be
  // another file.
  std::string untraceable;
};

// The records of a tracer log by kind, each path absolute: the tracer joins a
// relative one to the directory the process was in when it made the call.
struct TraceRecords {
  std::vector<std::string> reads;   // R
  std::vector<std::string> fresh_reads;  // N: read, and changed since the run began
  std::vector<std::string> absent;  // M
  std::vector<std::string> tools;   // P
  std::vector<std::string> handshakes;  // H: one per P of a process that records every kind
  std::vector<std::string> loaded;   // L: shared objects the processes loaded
  std::vector<std::string> search_absent;  // S: a loader or exec search candidate, absent
  std::vector<std::string> written;  // W: opened for writing
  std::vector<std::string> created;  // C: created by the call that opened it
  std::vector<std::string> dirs;     // D: found to be a directory (listed, by an old tracer)
  std::vector<std::string> listed;   // E: a directory listed
  std::vector<std::string> unsupported;  // U: an outcome no record can state
  std::vector<std::string> unresolvable;  // Q: resolved in a way no record states
};

// The paths a reader may find gone after the run without a file the run read
// going missing from its inputs: each was created by the run (C) and read only
// once it had changed since the run began (N, never R). A file read and then
// made again at its name, as moving an input aside and back does, was another
// file when it was first read. Spelled as WithoutDotSegments gives them, sorted.
std::vector<std::string> VanishablePaths(const TraceRecords& records);

// Why the records cannot stand for every process of the run, or empty: a Q
// record, whatever it names, or a process that announced itself (P) without
// the handshake (H) of a tracer writing every kind -- one that dropped
// VCACHE_TRACE_RECORDS, or an older tracer chosen by VCACHE_TRACER.
std::string TraceProtocolGap(const TraceRecords& records);

// `raw` without "." components and doubled separators, which never change what
// a path names, and with its ".." kept. A trailing "/" or "/." stays: it asks
// for a directory, so "x/" is absent while x is a regular file.
std::string ProbeSpelling(const std::string& raw);

// True when `path` has a ".." component.
bool HasParentComponent(const std::string& path);

// Why the U records of a trace leave its inputs unknown, or empty. One that
// names process or kernel state (IsIgnoredPath) says nothing about the inputs:
// a shell opening /dev/tty with no terminal.
std::string UntraceableAccess(const std::vector<std::string>& unsupported);

// The listings of a trace (E) that say something about the inputs, spelled as
// WithoutDotSegments gives them, sorted: a listing of process or kernel state
// (/proc/self/fd) does not. `untraceable` gets why one cannot be trusted: a
// path that is ignored state only through "..".
std::vector<std::string> SelectListings(const std::vector<std::string>& listed,
                                        std::string* untraceable);

// The digest of the names in directory `dir`, sorted, "." and ".." left out;
// nullopt when it cannot be listed. What a listing found is checked by it.
std::optional<std::string> ListingDigest(const std::string& dir);

// The variable, and its value, that ask the tracer for every record kind of
// TraceRecords; without it a process records R, M (ENOENT), P, L, W and listed
// D only, for readers that refuse a kind they do not know.
inline constexpr const char* kTraceRecordsEnv = "VCACHE_TRACE_RECORDS";
inline constexpr const char* kTraceRecordsVersion = "2";

// The variable that tells the tracer when the run began, and its value now:
// nanoseconds of CLOCK_REALTIME_COARSE, the clock the kernel stamps files
// with, so a file changed after it has a ctime no earlier.
inline constexpr const char* kTraceStartEnv = "VCACHE_TRACE_START";
std::string TraceStartNow();

// Initializes mapped transport before launching any writer. False selects
// legacy text for the whole invocation; the caller must override the format
// environment in either case.
bool PrepareTraceLog(const std::string& log_path);

// False when the log cannot be read, any record is malformed or relative, or
// publication is incomplete (including the legacy "!" sentinel); for the
// reason ParseTraceLog gives. A relative record comes from a tracer that wrote
// paths as the process spelled them, and its working directory is unknown.
bool ReadTraceRecords(const std::string& log_path, TraceRecords* out);

// True when the tracer could not record something and said so beside the log.
bool TraceMarkedIncomplete(const std::string& log_path);

// VCACHE_TRACER when set, else vcache-fstrace.so beside this binary; empty
// when this binary cannot locate itself.
std::string TracerPath();

// True when `tracer` is an ELF shared object of this binary's class, byte
// order and machine. ld.so refuses to preload anything else, and says so on
// the traced process's stderr, which a cached entry would replay.
bool TracerLoadsHere(const std::string& tracer);

// The message ld.so writes to stderr when it ignores an LD_PRELOAD entry.
inline constexpr std::string_view kPreloadIgnoredMessage = "from LD_PRELOAD cannot be preloaded";

// False when ld.so would not see `tracer` as one entry of LD_PRELOAD, which it
// splits at spaces and colons: every piece would be refused on stderr, under
// names WithoutPreloadRefusals cannot recognise.
bool TracerPathPreloadable(const std::string& tracer);

// `stderr_text` without ld.so's refusals to preload `tracer`, each exactly the
// span ld.so wrote, so a diagnostic it interrupted stays whole. Sets `removed`
// when there was one: some process of the traced tree did not load the
// tracer, and a cached entry must not replay what preloading it caused. A
// refusal of any other object is the build's own doing and stays.
std::string WithoutPreloadRefusals(const std::string& stderr_text, const std::string& tracer,
                                   bool* removed);

// Parses a tracer log. `outputs` are the files this link writes; they are
// excluded from every set, since an output is not an input to itself.
// `cwd` resolves relative `outputs`; the records are absolute.
//
// Returns false when the log cannot be read or any record is malformed. A
// partially readable trace is not a usable input set: the missing record may be
// the only evidence that a later hit should be invalidated.
bool ParseTraceLog(const std::string& log_path,
                   const std::vector<std::string>& outputs,
                   const std::string& cwd, LinkTrace* out);

// True for a path whose state must not enter a cache key: process and kernel
// state, temporary directories, locale and gconv data, the terminal.
//
// Exposed for testing, because the exclusion list is exactly the part where a
// mistake is silent in both directions.
bool IsIgnoredPath(const std::string& path);

}  // namespace vcache::core
