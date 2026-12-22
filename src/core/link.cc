// SPDX-FileCopyrightText: 2026 Unto Labs
// SPDX-License-Identifier: Apache-2.0
#include "core/link.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <set>

#include "args/link_args.h"
#include "core/compile.h"
#include "core/cost.h"
#include "core/cxx_manifest.h"
#include "core/depfile.h"
#include "core/link_trace.h"
#include "core/manifest.h"
#include "core/stats.h"
#include "daemon/client.h"
#include "hash/file_memo.h"
#include "hash/hasher.h"
#include "storage/disk_storage.h"
#include "storage/storage.h"
#include "util/fs.h"
#include "util/log.h"
#include "util/str.h"
#include "util/subprocess.h"

namespace vcache::core {

#ifdef __linux__
namespace {

// Bumped independently of the compile key: the two never share entries.
constexpr std::string_view kLinkKeyVersion = "vcache-link-v8";
constexpr std::string_view kLinkManifestHeader = "vcache-linkmanifest-2";

// How many remembered input-states one manifest holds, matching the dependency
// scan's reasoning: alternating between two branches should keep hitting rather
// than each run overwriting the state the other just stored.
constexpr size_t kMaxLinkManifestEntries = 8;

// Environment variables that change what a link produces, or which linker
// and which of its shared objects run. PATH and LD_LIBRARY_PATH are searched
// for collect2's ld and for libbfd or libLLVM; GNU ld also searches
// LD_LIBRARY_PATH for a shared library's own DT_NEEDED libraries. Those that
// are only searched are keyed canonically, so mapped checkouts share entries;
// the rest as they are: GNU ld copies LD_RUN_PATH into the output when no
// -rpath is given, and an empty LDEMULATION fails where an unset one links.
struct LinkEnvVar {
  const char* name;
  bool only_searched;
};
constexpr LinkEnvVar kLinkEnvVars[] = {
    {"LIBRARY_PATH", true},     {"COMPILER_PATH", true},       {"GCC_EXEC_PREFIX", true},
    {"LD_LIBRARY_PATH", true},  {"PATH", true},                {"LD_RUN_PATH", false},
    {"SOURCE_DATE_EPOCH", false}, {"LDEMULATION", false},      {"GNUTARGET", false},
    {"COLLECT_NO_DEMANGLE", false},
};

// "unset", or "=" and the value: set to empty is not unset.
std::string KeyedLinkEnvValue(const char* value,
                              const std::function<std::string(std::string)>& map) {
  return value != nullptr ? "=" + map(value) : std::string("unset");
}

struct LinkManifestEntry {
  std::string result_key;
  std::vector<std::pair<std::string, std::string>> inputs;  // canonical, digest
  // Executables that ran, which must still run: a tool that lost its execute
  // permission fails the link, whatever its bytes.
  std::vector<std::pair<std::string, std::string>> tools;   // canonical, digest
  std::vector<std::string> absent;                          // canonical
  std::vector<std::string> dirs;                            // canonical
  std::vector<std::pair<std::string, std::string>> listings;  // canonical, ListingDigest
  // The digest of LiteralLinkPlace, for an entry whose output holds where the
  // link ran (gcc's LTO writes the working directory into the debug info it
  // generates); empty for one any mapped checkout may share.
  std::string place;
};

// "entry <key>", then "I <digest> <path>" / "X <digest> <path>" / "A <path>" /
// "D <path>" / "E <digest> <path>" / "K <digest>" lines. The digest comes first so a path
// containing spaces still parses.
std::string RenderLinkManifest(const std::vector<LinkManifestEntry>& entries) {
  std::string out(kLinkManifestHeader);
  out.push_back('\n');
  for (const LinkManifestEntry& e : entries) {
    out += "entry " + e.result_key + "\n";
    if (!e.place.empty()) out += "K " + e.place + "\n";
    for (const auto& [path, digest] : e.tools) {
      out += "X " + digest + " " + path + "\n";
    }
    for (const auto& [path, digest] : e.inputs) {
      out += "I " + digest + " " + path + "\n";
    }
    for (const std::string& path : e.absent) out += "A " + path + "\n";
    for (const std::string& path : e.dirs) out += "D " + path + "\n";
    for (const auto& [path, digest] : e.listings) out += "E " + digest + " " + path + "\n";
  }
  return out;
}

bool ParseLinkManifest(const std::string& text,
                       std::vector<LinkManifestEntry>* entries) {
  const auto lines = util::Split(text, '\n', /*skip_empty=*/true);
  if (lines.empty() || lines.front() != kLinkManifestHeader) return false;
  for (size_t i = 1; i < lines.size(); ++i) {
    const std::string& line = lines[i];
    if (util::StartsWith(line, "entry ")) {
      LinkManifestEntry e;
      e.result_key = line.substr(6);
      if (e.result_key.size() != hash::kDigestHexLen) return false;
      entries->push_back(std::move(e));
      continue;
    }
    if (entries->empty()) return false;
    if (util::StartsWith(line, "I ") || util::StartsWith(line, "X ") ||
        util::StartsWith(line, "E ")) {
      if (line.size() < 2 + hash::kDigestHexLen + 2) return false;
      const std::string digest = line.substr(2, hash::kDigestHexLen);
      if (line[2 + hash::kDigestHexLen] != ' ') return false;
      (line[0] == 'X'   ? entries->back().tools
       : line[0] == 'E' ? entries->back().listings
                        : entries->back().inputs)
          .emplace_back(line.substr(3 + hash::kDigestHexLen), digest);
      continue;
    }
    if (util::StartsWith(line, "A ")) {
      entries->back().absent.push_back(line.substr(2));
      continue;
    }
    if (util::StartsWith(line, "D ")) {
      entries->back().dirs.push_back(line.substr(2));
      continue;
    }
    if (util::StartsWith(line, "K ")) {
      entries->back().place = line.substr(2);
      if (entries->back().place.size() != hash::kDigestHexLen) return false;
      continue;
    }
    return false;
  }
  return true;
}

// The errno of a failed hash that means the path is not there. Any other
// failure leaves bytes the link may use unknown: a refused permission, a read
// error, or a file that is not regular (hash::HashFileMemoized: EISDIR, EINVAL;
// ENXIO, a socket).
bool InputAbsent(int error) { return error == ENOENT || error == ENOTDIR; }

// Where this link runs, as written: the working directory and every root's
// local path.
std::string LiteralLinkPlace(const RootMap& roots) {
  hash::Hasher h;
  h.UpdateDelimited(util::CurrentDir());
  for (const Root& root : roots.roots()) h.UpdateDelimited(root.path);
  return h.Hex();
}

// Both halves of the correctness condition. Every recorded input must still
// hash the same, and every recorded absent path must still be absent; every
// directory found must still be one, and an entry tied to where its link ran
// serves only there.
bool LinkManifestStillHolds(const LinkManifestEntry& e, const RootMap& roots,
                            const std::string& memo_dir) {
  if (!e.place.empty() && e.place != LiteralLinkPlace(roots)) {
    VCACHE_LOG("link manifest: the entry's output names another checkout");
    return false;
  }
  for (const auto& [canonical, digest] : e.tools) {
    const std::string local = roots.Localize(canonical);
    if (!util::IsExecutableFile(local)) {
      VCACHE_LOG("link manifest: a tool cannot run: " + local);
      return false;
    }
    auto actual = hash::HashFileMemoized(local, memo_dir);
    if (!actual || *actual != digest) {
      VCACHE_LOG("link manifest: tool changed: " + local);
      return false;
    }
  }
  for (const auto& [canonical, digest] : e.inputs) {
    const std::string local = roots.Localize(canonical);
    auto actual = hash::HashFileMemoized(local, memo_dir);
    if (!actual) {
      VCACHE_LOG("link manifest: input is gone: " + local);
      return false;
    }
    if (*actual != digest) {
      VCACHE_LOG("link manifest: input changed: " + local);
      return false;
    }
  }
  // Something now exists where the recorded link found nothing, and the
  // search that produced this entry would resolve differently today.
  if (auto appeared = FindAppearedPath(e.absent, roots)) {
    VCACHE_LOG("link manifest: an absent path " + *appeared);
    return false;
  }
  for (const std::string& canonical : e.dirs) {
    const std::string local = roots.Localize(canonical);
    if (!util::IsDirectory(local)) {
      VCACHE_LOG("link manifest: no longer a directory: " + local);
      return false;
    }
  }
  for (const auto& [canonical, digest] : e.listings) {
    const std::string local = roots.Localize(canonical);
    if (ListingDigest(local) != digest) {
      VCACHE_LOG("link manifest: a listed directory holds other names: " + local);
      return false;
    }
  }
  return true;
}

// The newer of a file's mtime and ctime: ctime moves too when a file is
// renamed into place or copied with its mtime kept.
std::optional<int64_t> LastChangeNs(const std::string& path) {
  struct stat st;
  if (::stat(path.c_str(), &st) != 0) return std::nullopt;
  const auto ns = [](const struct timespec& ts) {
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
  };
  return std::max(ns(st.st_mtim), ns(st.st_ctim));
}

using NamedDigests = std::map<std::string, std::string>;

// Whether every named input still hashes as it did for the pre-key. The linker
// opened each one some time between, so one that changed meanwhile may be what
// it linked, and the key does not describe it.
bool NamedInputsUnchanged(const NamedDigests& before, const std::string& memo_dir,
                          std::string* changed) {
  for (const auto& [path, digest] : before) {
    if (hash::HashFileMemoized(path, memo_dir) != digest) {
      *changed = path;
      return false;
    }
  }
  return true;
}

// A flag whose value the link only searches or reads, never copies into what
// it writes: keyed canonically, so mapped checkouts share entries. `previous`
// is the token before, for a flag whose value is the next token.
bool LinkArgOnlySearched(const std::string& arg, const std::string& previous) {
  static constexpr std::string_view kValueFlags[] = {"-L", "-B", "--sysroot"};
  for (std::string_view flag : kValueFlags) {
    if (previous == flag) return true;
  }
  static constexpr std::string_view kPrefixes[] = {
      "-L", "-B", "--sysroot=", "-Wl,-L", "-Wl,-rpath-link,", "-Wl,-rpath-link=",
      "-Wl,--rpath-link,", "-Wl,--rpath-link=", "-Wl,--version-script=", "-Wl,--dynamic-list=",
      "-Wl,-T,", "-Wl,--retain-symbols-file=", "-fuse-ld=", "--ld-path=", "-specs=", "--specs=",
      "-fprofile-use=",
  };
  for (std::string_view prefix : kPrefixes) {
    if (util::StartsWith(arg, prefix)) return true;
  }
  return false;
}

// The token as the key holds it. A prefix map is keyed with its old prefix
// canonical and its replacement as written: the replacement is what the
// output holds.
std::string KeyedLinkArg(const std::string& arg, const std::string& previous,
                         const RootMap& roots) {
  if (LinkArgOnlySearched(arg, previous)) return roots.CanonicalizeText(arg);
  static constexpr std::string_view kPrefixMaps[] = {
      "-ffile-prefix-map=", "-fdebug-prefix-map=", "-fmacro-prefix-map=",
      "-fprofile-prefix-map=",
  };
  for (std::string_view prefix : kPrefixMaps) {
    if (!util::StartsWith(arg, prefix)) continue;
    const std::string value = arg.substr(prefix.size());
    const size_t equals = value.find('=');
    if (equals == std::string::npos) return arg;
    return std::string(prefix) + roots.Canonicalize(value.substr(0, equals)) +
           value.substr(equals);
  }
  return arg;
}

// The part of the key that can be computed without running anything.
//
// Every executable of a project names the same few archives, and at -O0 -g
// they are large: dc's 80 links name 90 GB between them, and hashing that in
// full for every link was most of what caching the links cost. A file's digest
// is remembered by its identity (hash/file_memo.h), as a compile's headers are,
// so an archive is hashed once and not once per link that names it; one named
// twice on a command line is hashed once either way.
//
// The command line is hashed in order, each named input's digest where it was
// named: GNU ld and mold search an archive only for the symbols undefined when
// they reach it. The working directory is hashed too, as the C/C++ manifest
// key does: the traced inputs of a hit are checked where they were recorded,
// so `-L.` in one directory must not find an entry recorded in another. Each
// output is hashed with its role, so a hit cannot put the map where the
// binary was asked for. The umask is hashed, as the output's mode follows it.
//
// A path the link only reads or searches is keyed by its canonical spelling,
// so two checkouts of one revision derive one key. Anything else may be copied
// into the output as written -- an -rpath, a -soname, a --dynamic-linker,
// LD_RUN_PATH -- and is keyed as written. A map lists every input as the link
// found it, as spelled, so a link that writes one keys every flag and
// variable as written, and the driver's path, whose crt files it names in
// full; its working directory, which a relative spelling leaves out of the
// map, stays canonical.
//
// A named input that is not there, or cannot be read, declines the link: one
// missing fails the link anyway, and one unreadable has bytes the key cannot
// describe. Nullopt sets `declined`. `named_digests` gets what each input
// hashed to, for the check after the link that it still does
// (NamedInputsUnchanged).
std::optional<std::string> ComputePreKey(const args::LinkArgs& parsed, const RootMap& roots,
                                         const CompilerId& driver_id,
                                         const std::string& memo_dir,
                                         std::optional<Decision>* declined,
                                         NamedDigests* named_digests_out) {
  NamedDigests& named_digests = *named_digests_out;
  for (const std::string& in : parsed.inputs) {
    if (named_digests.contains(in)) continue;
    const std::optional<std::string> digest = hash::HashFileMemoized(in, memo_dir);
    if (!digest) {
      const bool missing = InputAbsent(errno);
      VCACHE_LOG("link: cannot read the named input " + in + ": " + std::strerror(errno));
      *declined = Decision(missing ? Reason::kLinkInputMissing : Reason::kUnreadableSource, in);
      return std::nullopt;
    }
    named_digests.emplace(in, *digest);
  }
  const bool writes_map = std::find(parsed.extra_output_roles.begin(),
                                    parsed.extra_output_roles.end(),
                                    "map") != parsed.extra_output_roles.end();
  const auto canonical = [&](const std::string& text) {
    return writes_map ? text : roots.CanonicalizeText(text);
  };
  hash::Hasher h;
  h.UpdateDelimited(kLinkKeyVersion);
  h.UpdateDelimited(driver_id.fingerprint);
  h.UpdateDelimited(roots.Fingerprint());
  h.UpdateDelimited(roots.Canonicalize(util::CurrentDir()));
  if (writes_map) {
    // gcc's driver names its own crt files and directories in full.
    h.UpdateDelimited("driver-path");
    h.UpdateDelimited(util::FindInPath(parsed.driver, util::SelfPath().value_or("")).value_or(""));
  }
  h.UpdateDelimited("umask");
  h.UpdateU64(util::ProcessUmask());
  h.UpdateDelimited("output");
  h.UpdateDelimited(canonical(parsed.output));
  for (size_t i = 0; i < parsed.extra_outputs.size(); ++i) {
    h.UpdateDelimited(parsed.extra_output_roles[i]);
    h.UpdateDelimited(canonical(parsed.extra_outputs[i]));
  }
  hash::Hasher args_hasher, inputs_hasher;
  std::string previous;
  for (const args::LinkArgs::KeyToken& token : parsed.key_tokens) {
    const std::string text = writes_map ? token.text
                             : token.input ? roots.CanonicalizeText(token.text)
                                           : KeyedLinkArg(token.text, previous, roots);
    previous = token.text;
    h.UpdateDelimited(token.input ? "input" : "arg");
    h.UpdateDelimited(text);
    (token.input ? inputs_hasher : args_hasher).UpdateDelimited(text);
    if (token.input) {
      h.UpdateDelimited(named_digests.at(token.text));
      inputs_hasher.UpdateDelimited(named_digests.at(token.text));
    }
  }
  for (const LinkEnvVar& var : kLinkEnvVars) {
    h.UpdateDelimited(var.name);
    h.UpdateDelimited(KeyedLinkEnvValue(std::getenv(var.name), [&](const std::string& value) {
      return var.only_searched ? canonical(value) : value;
    }));
  }
  // As the compile key holds them: the driver reads these before anything.
  for (const auto& [name, value] : DriverEnvironment()) {
    h.UpdateDelimited(name);
    h.UpdateDelimited(value);
  }

  // Per-group digests, so a key that differs between two checkouts can be
  // narrowed to the group responsible by diffing two logs, rather than by
  // bisecting the whole command line.
  if (util::LoggingEnabled()) {
    VCACHE_LOG("link key groups: driver=" + driver_id.fingerprint.substr(0, 16) +
               " roots=" + roots.Fingerprint() +
               " cwd=" + roots.Canonicalize(util::CurrentDir()) +
               " args=" + args_hasher.Hex().substr(0, 16) +
               " inputs=" + inputs_hasher.Hex().substr(0, 16) +
               (writes_map ? " as-written" : ""));
  }
  return h.Hex();
}

// Link outputs are kept as DiskStorage files under this suffix, content-
// addressed by their digest.
const std::string kLinkOutputSuffix = "linkout";

// Every output the link is expected to write, the -o output first and the
// rest in their command-line order: a stored entry lists them so, and each
// role keeps its place.
std::vector<std::string> AllOutputs(const args::LinkArgs& parsed) {
  std::vector<std::string> out{parsed.output};
  out.insert(out.end(), parsed.extra_outputs.begin(), parsed.extra_outputs.end());
  return out;
}

// The meta line that holds each stored output's mode, in output order. The
// linker's mode is not only the umask's: GNU ld under umask 0100 makes 0677,
// and a hit restores exactly what the link made.
constexpr std::string_view kOutputModesMeta = "output_modes:";

std::string RenderOutputModes(const std::vector<mode_t>& modes) {
  std::string line(kOutputModesMeta);
  for (mode_t mode : modes) {
    char octal[16];
    std::snprintf(octal, sizeof octal, " %o", static_cast<unsigned>(mode & 07777));
    line += octal;
  }
  return line + "\n";
}

}  // namespace

std::optional<std::vector<mode_t>> LinkOutputModes(const storage::Blob& blob) {
  for (const std::string& line : util::Split(blob.meta, '\n', /*skip_empty=*/true)) {
    if (!util::StartsWith(line, kOutputModesMeta)) continue;
    std::vector<mode_t> modes;
    for (const std::string& word : util::Split(line.substr(kOutputModesMeta.size()), ' ',
                                               /*skip_empty=*/true)) {
      if (word.empty() || word.size() > 4 ||
          word.find_first_not_of("01234567") != std::string::npos) {
        return std::nullopt;
      }
      modes.push_back(static_cast<mode_t>(std::stoul(word, nullptr, 8)));
    }
    if (modes.size() != blob.files.size()) return std::nullopt;
    return modes;
  }
  return std::nullopt;
}

namespace {

// Clones the stored output to a private name beside `output` and verifies the
// clone, returning its name; the caller renames it into place. Verifying the
// source and cloning it afterwards would let an eviction or a replacement in
// between publish bytes that were never checked; a reflink shares the source's
// extents at the moment of cloning, so hashing the clone checks exactly what is
// published.
std::optional<std::string> StageVerifiedClone(const std::string& stored,
                                              const std::string& digest,
                                              const std::string& output, mode_t mode,
                                              const std::string* localized = nullptr) {
  const auto temp = util::CloneToTempBeside(stored, output);
  if (!temp) {
    VCACHE_LOG("link hit: cannot clone " + stored + " beside " + output + ": " +
               std::strerror(errno));
    return std::nullopt;
  }
  const std::string tmp_path = *temp;
  const auto fail = [&]() -> std::optional<std::string> {
    util::RemoveFile(tmp_path);
    return std::nullopt;
  };

  if (localized && !util::WriteFileAtomic(tmp_path, *localized, /*durable=*/false)) return fail();
  const auto clone_digest = hash::HashFile(tmp_path);
  if (!clone_digest || *clone_digest != digest) {
    VCACHE_LOG("link hit: stored output failed digest verification: " + stored);
    return fail();
  }
  struct stat st;
  if (::chmod(tmp_path.c_str(), mode) != 0 || ::stat(tmp_path.c_str(), &st) != 0 ||
      (st.st_mode & 07777) != mode) {
    VCACHE_LOG("link hit: cannot give the restored output its mode: " + output);
    return fail();
  }
  return tmp_path;
}

}  // namespace

bool LinkOutputSetMatches(const storage::Blob& blob,
                          const std::vector<std::string>& outputs) {
  std::vector<std::string> stored_names;
  stored_names.reserve(blob.files.size());
  for (const storage::BlobFile& f : blob.files) stored_names.push_back(f.name);
  // In order: the first is the -o output, and each other keeps its role.
  if (outputs != stored_names) {
    VCACHE_LOG("link hit: cached output set does not match this invocation");
    return false;
  }
  return true;
}

namespace {

bool LinkOutputDigestValid(const std::string& digest) {
  return digest.size() == hash::kDigestHexLen &&
         std::all_of(digest.begin(), digest.end(), [](unsigned char value) {
           return std::isxdigit(value) != 0;
         });
}

// The stored outputs of one output path, newest first. Every relink of a
// changed program stores a new output, content-addressed, and nothing else
// would remove the old one before the size budget does: a project's full
// relink adds the size of all its programs again (8.6 GB for dc's 80). With
// `link_outputs_per_path` set, the list is cut to that many and what falls off
// is removed, so a relink replaces an old output instead of adding one.
//
// The list is local bookkeeping, as the sidecars are, and every way it can be
// wrong costs a relink and never a wrong output: a removed output makes the
// entries naming it fail to find it, and a hit finds every output before it
// places any (MaterializeOutputs); a hit that already found an output but loses
// it before cloning fails its clone and links; an output already cloned is
// unaffected. A list lost to eviction or to two concurrent updates leaves its
// outputs to the size budget, as before this list existed.
constexpr std::string_view kLinkOutputListHeader = "vcache-linkoutputs-1";

std::string LinkOutputListKey(const std::string& canonical_output) {
  hash::Hasher h;
  h.UpdateDelimited(kLinkOutputListHeader);
  h.UpdateDelimited(canonical_output);
  return h.Hex();
}

std::string CanonicalLinkOutput(const std::string& output, const RootMap& roots) {
  return roots.Canonicalize(util::AbsoluteLexical(
      !output.empty() && output.front() == '/' ? output : util::CurrentDir() + "/" + output));
}

// Puts `digest` first in the list of `output`'s stored outputs and removes the
// stored outputs that fall past `kept`.
void KeepNewestLinkOutputs(storage::DiskStorage* disk, const std::string& output,
                           const RootMap& roots, const std::string& digest, uint64_t kept) {
  if (kept == 0 || !LinkOutputDigestValid(digest)) return;
  const std::string canonical = CanonicalLinkOutput(output, roots);
  const std::string key = LinkOutputListKey(canonical);
  std::vector<std::string> digests{digest};
  std::string stored;
  storage::Blob list;
  if (disk->Get(key, &stored) && storage::DeserializeBlob(stored, &list) &&
      list.has_dep_manifest) {
    const auto lines = util::Split(list.dep_manifest, '\n', /*skip_empty=*/true);
    if (!lines.empty() && lines.front() == kLinkOutputListHeader) {
      if (lines.size() > 1 && lines[1] == digest && lines.size() - 1 <= kept) return;
      for (size_t i = 1; i < lines.size(); ++i) {
        if (LinkOutputDigestValid(lines[i]) && lines[i] != digest) digests.push_back(lines[i]);
      }
    }
  }
  std::vector<std::string> dropped;
  if (digests.size() > kept) {
    dropped.assign(digests.begin() + static_cast<std::ptrdiff_t>(kept), digests.end());
    digests.resize(kept);
  }
  storage::Blob updated;
  updated.dep_manifest =
      std::string(kLinkOutputListHeader) + "\n" + util::Join(digests, "\n") + "\n";
  updated.has_dep_manifest = true;
  // Removing only once the shorter list is written keeps an output this list
  // still names, should the write fail.
  if (!disk->Put(key, storage::SerializeBlob(updated))) return;
  for (const std::string& old : dropped) {
    disk->RemoveFile(old, kLinkOutputSuffix);
    VCACHE_LOG("link: removed an older stored output of " + canonical + ": " + old);
  }
}

using LinkDepfiles = std::map<std::string, std::string>;

bool SupportedLinkDepPath(const std::string& path) {
  return !path.empty() && std::none_of(path.begin(), path.end(), [](unsigned char ch) {
    return ch <= ' ' || ch == 127 || ch == '\\' || ch == ':' || ch == '#' || ch == '$';
  });
}

bool SupportedLinkDepfile(const DepFile& dep, const std::string& output) {
  if (!dep.env_deps.empty() || dep.rules.empty() ||
      dep.rules.front().targets != std::vector<std::string>{output}) return false;
  std::set<std::string> prerequisites(dep.rules.front().prerequisites.begin(),
                                      dep.rules.front().prerequisites.end());
  if (prerequisites.empty()) return false;
  for (size_t i = 0; i < dep.rules.size(); ++i) {
    const auto& rule = dep.rules[i];
    if (i != 0 && (!rule.prerequisites.empty() || rule.targets.size() != 1 ||
                  !prerequisites.contains(rule.targets.front()))) return false;
    for (const auto& path : rule.targets) {
      if (!SupportedLinkDepPath(path)) return false;
    }
    for (const auto& path : rule.prerequisites) {
      if (!SupportedLinkDepPath(path)) return false;
    }
  }
  return true;
}

// Roots are real directories, so an absolute spelling below one with no `.` or
// `..` component can only leave every root through a link inside the checkout
// (Sunbird's qbuild points at a shared export). Its canonical spelling localizes
// to the destination checkout's own spelling of that entry, which is what that
// checkout's linker opens and its key hashed.
bool SpelledInsideRoot(const std::string& input, const RootMap& roots) {
  return roots.Covers(input) && util::AbsoluteLexical(input) == input;
}

bool ReadFreshLinkDepfiles(const args::LinkArgs& parsed, const RootMap& roots,
                          const std::string& trace_log, const LinkTrace& trace,
                          LinkDepfiles* local, LinkDepfiles* canonical) {
  if (parsed.dependency_outputs.empty()) return true;
  TraceRecords records;
  if (!ReadTraceRecords(trace_log, &records)) return false;
  // Linkers can emit spaces and backslashes without Make escaping. Checking
  // only parsed tokens could accept a split or silently unescaped filename.
  for (const auto* paths : {&records.reads, &records.tools, &records.loaded}) {
    for (const auto& path : *paths) {
      if (!SupportedLinkDepPath(path)) {
        VCACHE_LOG("link depfile: traced path needs escaping: " + path);
        return false;
      }
    }
  }
  std::set<std::string> observed;
  for (const auto* paths : {&trace.inputs, &trace.tools}) {
    for (const auto& path : *paths) {
      if (const auto real = util::RealPath(path)) observed.insert(*real);
    }
  }
  for (const auto& path : parsed.dependency_outputs) {
    const auto text = util::ReadFile(path);
    auto dep = text ? ParseDepFile(*text) : std::nullopt;
    if (!dep || !SupportedLinkDepfile(*dep, parsed.output)) {
      VCACHE_LOG("link depfile: unsupported shape: " + path);
      return false;
    }
    for (const auto& input : dep->rules.front().prerequisites) {
      const auto real = util::RealPath(input);
      if (!real || !observed.contains(*real)) {
        VCACHE_LOG("link depfile: prerequisite was not traced: " + input);
        return false;
      }
      // A root alias or a parent component must not leave a checkout's real
      // input behind as an apparently external, unremapped dependency.
      if (input.front() == '/' && (roots.Covers(input) || roots.Covers(*real)) &&
          roots.Canonicalize(input) != roots.Canonicalize(*real) &&
          !SpelledInsideRoot(input, roots)) {
        VCACHE_LOG("link depfile: ambiguous root spelling: " + input + " is " + *real);
        return false;
      }
    }
    local->emplace(path, RenderDepFile(*dep));
    RemapDepFile(&*dep, roots, MapDirection::kCanonicalize);
    if (!SupportedLinkDepfile(*dep, roots.Canonicalize(parsed.output))) return false;
    canonical->emplace(path, RenderDepFile(*dep));
  }
  return true;
}

bool ReadCachedLinkDepfiles(const storage::Blob& blob, const args::LinkArgs& parsed,
                           const RootMap& roots, storage::DiskStorage* disk,
                           LinkDepfiles* localized) {
  for (const auto& path : parsed.dependency_outputs) {
    const auto file = std::find_if(blob.files.begin(), blob.files.end(),
                                   [&](const auto& f) { return f.name == path; });
    if (file == blob.files.end() || !LinkOutputDigestValid(file->contents)) return false;
    const auto stored = disk->GetFile(file->contents, kLinkOutputSuffix);
    const auto text = stored ? util::ReadFile(*stored) : std::nullopt;
    if (!text || hash::HashString(*text) != file->contents) return false;
    auto dep = ParseDepFile(*text);
    if (!dep || !SupportedLinkDepfile(*dep, roots.Canonicalize(parsed.output))) return false;
    RemapDepFile(&*dep, roots, MapDirection::kLocalize);
    if (!SupportedLinkDepfile(*dep, parsed.output)) return false;
    const auto rendered = RenderDepFile(*dep);
    VCACHE_LOG("link depfile: output=" + path + " canonical=" + file->contents +
               " replay=" + hash::HashString(rendered));
    localized->emplace(path, rendered);
  }
  return true;
}

// A second name beside `path` for the file it names, or nullopt with errno set.
std::optional<std::string> HardLinkBeside(const std::string& path) {
  static unsigned attempts;
  const std::string dir = util::DirName(path);
  for (int tries = 0; tries < 16; ++tries) {
    const std::string name = (dir.empty() ? "" : dir + "/") + ".vcache-prev-" +
                             std::to_string(::getpid()) + "-" + std::to_string(attempts++) +
                             "-" + std::to_string(util::NowUnixNs() % 1000000007);
    if (::link(path.c_str(), name.c_str()) == 0) return name;
    if (errno != EEXIST) return std::nullopt;
  }
  return std::nullopt;
}

// kUnusable: nothing was placed, so the next manifest entry may still serve.
// kFailed: placing failed part way; the caller's files were put back as far as
// possible, and only a link puts them right.
enum class Materialized { kPlaced, kUnusable, kFailed };

Materialized MaterializeOutputs(const storage::Blob& blob,
                                const std::vector<std::string>& outputs,
                                storage::DiskStorage* disk, const LinkDepfiles& depfiles) {
  if (!LinkOutputSetMatches(blob, outputs)) return Materialized::kUnusable;
  const std::optional<std::vector<mode_t>> modes = LinkOutputModes(blob);
  if (!modes) {
    VCACHE_LOG("link hit: the entry does not say its outputs' modes");
    return Materialized::kUnusable;
  }

  std::vector<std::string> stored_paths;
  stored_paths.reserve(blob.files.size());
  for (const storage::BlobFile& f : blob.files) {
    // `contents` carries the digest, not the bytes. Link outputs are far too
    // large to move through a blob: a 2.2 GB shared library took 37 s to replay
    // that way against 51 s to link outright, and peaked at more memory than
    // the linker used. Cloning the stored file is a reflink where the
    // filesystem allows one.
    if (!LinkOutputDigestValid(f.contents)) {
      VCACHE_LOG("link hit: cached output has an invalid content digest");
      return Materialized::kUnusable;
    }
    // The disk cache evicts oldest-mtime-first across every file in its shards,
    // and DiskStorage::Get refreshes only the entry. GetFile refreshes the
    // output too, or a hot output ages out before its entry and every later
    // hit fails verification and relinks.
    //
    // Every output is found before any is placed, so an entry whose output
    // is not on this disk -- one recorded by another machine, whose S3 copy
    // carries only the digest -- places nothing and leaves the next entry free
    // to serve.
    auto stored = disk->GetFile(f.contents, kLinkOutputSuffix);
    if (!stored) {
      VCACHE_LOG("link hit: stored output is gone: " + f.contents);
      return Materialized::kUnusable;
    }
    stored_paths.push_back(std::move(*stored));
  }
  // Every output is cloned and verified before the first replaces the caller's
  // file: an output removed from the store meanwhile, by eviction or a trimmed
  // per-path list, then leaves every caller's file as it was, rather than a new
  // binary beside an old map and an old binary lost should the relink fail.
  std::vector<std::string> staged;
  const auto discard_staged = [&](size_t from) {
    for (size_t i = from; i < staged.size(); ++i) util::RemoveFile(staged[i]);
  };
  for (size_t i = 0; i < blob.files.size(); ++i) {
    const storage::BlobFile& f = blob.files[i];
    std::optional<std::string> temp;
    if (const auto dep = depfiles.find(f.name); dep != depfiles.end()) {
      // These bytes were authenticated before localization; an eviction now
      // cannot change the contents published to the caller.
      temp = StageVerifiedClone(stored_paths[i], hash::HashString(dep->second), f.name,
                                (*modes)[i], &dep->second);
    } else {
      temp = StageVerifiedClone(stored_paths[i], f.contents, f.name, (*modes)[i]);
    }
    if (!temp) {
      discard_staged(0);
      return Materialized::kUnusable;
    }
    staged.push_back(std::move(*temp));
  }
  // One output is placed by one rename, which either happens or does not. For
  // several, every caller's file is first kept under a private name, and each
  // is put back should a rename fail: the real link that follows may fail
  // too, and must not leave a new binary beside an old map or an old binary
  // lost. A kept file that cannot be put back stays where it is, and the log
  // names it: it may be the only copy left.
  std::vector<std::optional<std::string>> previous(staged.size());
  if (staged.size() > 1) {
    for (size_t i = 0; i < staged.size(); ++i) {
      const std::string& output = blob.files[i].name;
      struct stat st;
      if (::lstat(output.c_str(), &st) != 0) {
        if (errno == ENOENT) continue;
      } else if (S_ISDIR(st.st_mode)) {
        continue;  // the rename fails, and touches nothing
      } else if (const auto kept = HardLinkBeside(output)) {
        previous[i] = *kept;
        continue;
      }
      VCACHE_LOG("link hit: cannot keep the previous output while placing: " + output + ": " +
                 std::strerror(errno));
      for (const auto& made : previous) {
        if (made) util::RemoveFile(*made);
      }
      discard_staged(0);
      return Materialized::kUnusable;
    }
  }
  for (size_t i = 0; i < staged.size(); ++i) {
    if (::rename(staged[i].c_str(), blob.files[i].name.c_str()) == 0) continue;
    VCACHE_LOG("link hit: cannot rename the verified output into place: " + blob.files[i].name +
               ": " + std::strerror(errno));
    discard_staged(i);
    for (size_t placed = 0; placed < i; ++placed) {
      const std::string& output = blob.files[placed].name;
      // The test suite's stand-in for a rename that fails here: nothing else
      // can make the second rename into one directory fail after the first.
      const bool restore_refused = std::getenv("VCACHE_TEST_LINK_RESTORE_FAILS") != nullptr;
      const bool restored = !restore_refused &&
          (previous[placed] ? ::rename(previous[placed]->c_str(), output.c_str()) == 0
                            : ::unlink(output.c_str()) == 0 || errno == ENOENT);
      if (restored) {
        previous[placed].reset();
      } else {
        VCACHE_LOG("link hit: cannot put the previous output back: " + output +
                   (previous[placed] ? "; it is kept as " + *previous[placed] : ""));
        previous[placed].reset();
      }
    }
    for (size_t later = i; later < previous.size(); ++later) {
      if (previous[later]) util::RemoveFile(*previous[later]);
    }
    return Materialized::kFailed;
  }
  for (const auto& kept : previous) {
    if (kept) util::RemoveFile(*kept);
  }
  return Materialized::kPlaced;
}

bool LinkVerifyCandidateValid(const storage::Blob& blob,
                              const std::vector<std::string>& outputs,
                              storage::DiskStorage* disk) {
  if (!LinkOutputSetMatches(blob, outputs) || !LinkOutputModes(blob)) return false;
  for (const storage::BlobFile& file : blob.files) {
    if (!LinkOutputDigestValid(file.contents)) return false;
    const auto stored = disk->GetFile(file.contents, kLinkOutputSuffix);
    const auto digest = stored ? hash::HashFile(*stored) : std::nullopt;
    if (!digest || *digest != file.contents) {
      VCACHE_LOG("link verify: unusable cached output " + file.name + "; expected=" +
                 file.contents);
      return false;
    }
  }
  return true;
}

struct LinkVerifyCandidate {
  std::string result_key;
  // Validated digests and metadata survive eviction without holding large
  // sidecars in memory or placing cached bytes in the caller's output paths.
  std::vector<storage::BlobFile> files;
  std::vector<mode_t> modes;
};

}  // namespace

static std::optional<bool> MatchLinkOutputs(const std::vector<storage::BlobFile>& expected,
                                            const std::vector<mode_t>& modes,
                                            const LinkDepfiles& depfiles) {
  if (modes.size() != expected.size()) return std::nullopt;
  bool matches = true;
  bool readable = true;
  for (size_t i = 0; i < expected.size(); ++i) {
    const storage::BlobFile& file = expected[i];
    const auto dep = depfiles.find(file.name);
    const auto digest = dep == depfiles.end() ? hash::HashFile(file.name)
                                            : std::optional(hash::HashString(dep->second));
    // A hit gives an output the mode the stored link made it with.
    struct stat metadata;
    const bool have_metadata = ::stat(file.name.c_str(), &metadata) == 0;
    const mode_t fresh_mode = have_metadata ? metadata.st_mode & 07777 : 0;
    readable &= digest.has_value() && have_metadata;
    matches &= digest && *digest == file.contents && fresh_mode == modes[i];
    char mode_text[32];
    std::snprintf(mode_text, sizeof mode_text, "%o fresh_mode=%o",
                  static_cast<unsigned>(modes[i]), static_cast<unsigned>(fresh_mode));
    VCACHE_LOG("link verify: output=" + file.name + " cached=" + file.contents +
               " fresh=" + (digest ? *digest : "<unreadable>") + " cached_mode=" + mode_text);
  }
  return readable ? std::optional<bool>(matches) : std::nullopt;
}

std::optional<bool> LinkOutputsMatch(const std::vector<storage::BlobFile>& expected,
                                     const std::vector<mode_t>& modes) {
  return MatchLinkOutputs(expected, modes, {});
}

int RunLink(const std::vector<std::string>& argv, const Config& config,
            const RootMap& roots, storage::CacheChain* cache, bool* handled) {
  *handled = false;
  const std::string& cache_dir = config.disk.dir;

  args::LinkArgs parsed = args::ParseLink(argv);
  if (!parsed.is_link) return 0;
  *handled = true;

  if (parsed.uncacheable) {
    RecordDecision(cache_dir, *parsed.uncacheable);
    return RunPassthrough(argv);
  }

  const std::string tracer = TracerPath();
  if (tracer.empty() || ::access(tracer.c_str(), R_OK) != 0 || !TracerLoadsHere(tracer) ||
      !TracerPathPreloadable(tracer)) {
    // Without the tracer there is no absent set, and without an absent set a
    // hit cannot be shown to be sound. Decline rather than cache on a guess.
    RecordDecision(cache_dir, {Reason::kNoTracer, tracer});
    return RunPassthrough(argv);
  }
  if (!config.disk.enabled) {
    // Link outputs are content-addressed sidecars in the disk cache. A remote
    // blob alone only contains their digests and cannot materialise a hit.
    RecordDecision(cache_dir, Reason::kLinkWithoutDisk);
    return RunPassthrough(argv);
  }
  storage::DiskStorage disk(config.disk.dir, config.disk.max_size, config.read_only);
  const char* inherited_preload = std::getenv("LD_PRELOAD");
  if (inherited_preload != nullptr && *inherited_preload != '\0') {
    // A preloaded library can change linker behaviour, and it is loaded before
    // this tracer can observe it. Decline rather than key only its pathname and
    // miss an in-place content change.
    RecordDecision(cache_dir, {Reason::kInheritedPreload, inherited_preload});
    return RunPassthrough(argv);
  }

  // The driver's identity is its bytes; a driver that lost its execute
  // permission has the same bytes and fails the link.
  if (!util::FindInPath(parsed.driver, util::SelfPath().value_or(""))) {
    RecordDecision(cache_dir, {Reason::kToolNotExecutable, parsed.driver});
    return RunPassthrough(argv);
  }
  // A default ACL sets a new file's mode in place of the umask, and a staged
  // clone takes it as the linker's file would not, should the linker reuse
  // its old output.
  for (const std::string& output : AllOutputs(parsed)) {
    const std::string dir = util::DirName(output);
    if (util::HasDefaultAcl(dir.empty() ? "." : dir)) {
      RecordDecision(cache_dir, {Reason::kOutputDirDefaultAcl, dir.empty() ? "." : dir});
      return RunPassthrough(argv);
    }
  }
  const std::string check_mode = EnvOr("VCACHE_COMPILER_CHECK", "version");
  const CompilerId driver_id =
      ResolveCompilerId(parsed.driver, check_mode, cache_dir, roots);
  const std::string memo_dir = hash::FileDigestMemoDir(cache_dir);
  const auto started = std::chrono::steady_clock::now();
  std::optional<Decision> pre_key_declined;
  NamedDigests named_digests;
  const std::optional<std::string> computed_pre_key =
      ComputePreKey(parsed, roots, driver_id, memo_dir, &pre_key_declined, &named_digests);
  if (!computed_pre_key) {
    RecordDecision(cache_dir, *pre_key_declined);
    return RunPassthrough(argv);
  }
  const std::string pre_key = *computed_pre_key;
  const std::string pre_key_ms = util::MillisecondsSince(started);
  const std::vector<std::string> outputs = AllOutputs(parsed);

  VCACHE_LOG("link pre-key " + pre_key + " for " + parsed.output);

  bool media_failed = false;
  std::vector<LinkManifestEntry> entries;
  // The copy `entries` last grew from, and the layer of the first.
  storage::GetResult manifest_copy;
  std::string manifest_first_layer;
  const auto entries_of = [](const storage::GetResult& got) {
    std::vector<LinkManifestEntry> parsed_entries;
    storage::Blob manifest_blob;
    if (got.hit && storage::DeserializeBlob(got.value, &manifest_blob) &&
        manifest_blob.has_dep_manifest &&
        !ParseLinkManifest(manifest_blob.dep_manifest, &parsed_entries)) {
      VCACHE_LOG("link: manifest did not parse; starting a new one");
      parsed_entries.clear();
    }
    return parsed_entries;
  };
  const auto load_entries = [&]() {
    if (cache == nullptr) return;
    manifest_copy = cache->Get(pre_key);
    media_failed |= ReportCacheMediaErrors(manifest_copy.errors, cache_dir);
    manifest_first_layer = manifest_copy.layer;
    entries = entries_of(manifest_copy);
  };
  load_entries();

  std::optional<LinkVerifyCandidate> verify_candidate;
  // Set when a hit replaced some of the caller's outputs and then failed: only
  // a real link puts them right, so no later lookup may place outputs again.
  bool placement_failed = false;
  const auto try_link_hit = [&]() {
    if (cache == nullptr) return false;
    for (size_t i = 0;; ++i) {
      while (i == entries.size()) {
        // Every entry so far is ruled out; a slower layer may hold more.
        storage::GetResult next = NextManifestCopy(cache, pre_key, manifest_copy);
        media_failed |= ReportCacheMediaErrors(next.errors, cache_dir);
        if (!next.hit) return false;
        manifest_copy = std::move(next);
        AppendManifestStates(&entries, entries_of(manifest_copy),
                             &LinkManifestEntry::result_key);
      }
      const LinkManifestEntry& e = entries[i];
      if (!LinkManifestStillHolds(e, roots, memo_dir)) continue;
      storage::GetResult result = cache->Get(e.result_key);
      media_failed |= ReportCacheMediaErrors(result.errors, cache_dir);
      storage::Blob blob;
      if (!result.hit || !storage::DeserializeBlob(result.value, &blob)) {
        VCACHE_LOG("link: manifest entry matched but its result is gone");
        continue;
      }
      LinkDepfiles localized;
      if (!ReadCachedLinkDepfiles(blob, parsed, roots, &disk, &localized)) continue;
      if (config.link_verify) {
        if (!LinkVerifyCandidateValid(blob, outputs, &disk)) continue;
        for (auto& file : blob.files) {
          if (const auto dep = localized.find(file.name); dep != localized.end()) {
            file.contents = hash::HashString(dep->second);
          }
        }
        std::vector<mode_t> modes = *LinkOutputModes(blob);
        verify_candidate =
            LinkVerifyCandidate{e.result_key, std::move(blob.files), std::move(modes)};
        VCACHE_LOG("link verify: candidate=" + e.result_key + " pre_key=" + pre_key +
                   " compiler=" + driver_id.fingerprint + " command=" + util::Join(argv, " ") +
                   " roots=" + roots.DebugString());
        return false;
      }
      const Materialized placed = MaterializeOutputs(blob, outputs, &disk, localized);
      if (placed == Materialized::kUnusable) continue;
      if (placed == Materialized::kFailed) {
        placement_failed = true;
        break;
      }
      if (!config.read_only) {
        for (const storage::BlobFile& f : blob.files) {
          KeepNewestLinkOutputs(&disk, f.name, roots, f.contents, config.link_outputs_per_path);
        }
      }
      if (!blob.stderr_text.empty()) {
        ::fputs(roots.LocalizeText(blob.stderr_text).c_str(), stderr);
      }
      VCACHE_LOG("link hit on " + result.layer + ": pre-key " + pre_key_ms + " ms, total " +
                 util::MillisecondsSince(started) + " ms");
      RecordCounter(cache_dir, result.layer == "s3" ? Counter::kHitS3
                                                    : Counter::kHitDisk);
      if (manifest_copy.layer != manifest_first_layer && !config.read_only &&
          !cache->remote()) {
        // Matched in a slower layer's copy: the faster layers get the merged
        // manifest, so the next lookup stops at the first. Re-read first, as
        // a store does, to keep a concurrent build's state.
        storage::GetResult local = cache->GetLocal(pre_key);
        media_failed |= ReportCacheMediaErrors(local.errors, cache_dir);
        storage::Blob manifest_blob;
        manifest_blob.dep_manifest = RenderLinkManifest(MergeManifestStates(
            e, entries_of(local), entries, &LinkManifestEntry::result_key));
        manifest_blob.has_dep_manifest = true;
        media_failed |= ReportCacheMediaErrors(
            cache->PutBefore(pre_key, storage::SerializeBlob(manifest_blob),
                             manifest_copy.layer)
                .errors,
            cache_dir);
      }
      return true;
    }
    return false;
  };
  if (!config.recache && try_link_hit()) {
    return media_failed && config.error_on_cache_media_failure ? kCacheMediaFailureExit : 0;
  }
  auto session = daemon::DaemonClient::OpenCompileSession(config);
  if (session && config.daemon.single_flight && !config.recache && cache != nullptr &&
      !placement_failed) {
    const auto cost_key = ComputeCostKey("link", parsed.output, "", parsed.key_args, roots);
    const auto outcome = session->AcquireLease(pre_key,
        daemon::LeaseWaitBoundMs(cache_dir, cost_key));
    if (outcome != daemon::LeaseOutcome::kCompile) {
      verify_candidate.reset();
      entries.clear();
      load_entries();
      if (try_link_hit()) {
        session->ReleaseLease(true);
        return media_failed && config.error_on_cache_media_failure ? kCacheMediaFailureExit : 0;
      }
    }
  }
  RecordCounter(cache_dir, Counter::kMiss);

  // ---- miss: run the link under the tracer --------------------------------

  auto temp_dir = util::MakeScratchDir(cache_dir, "vcache-link-");
  if (!temp_dir) {
    if (verify_candidate) {
      RecordCounter(cache_dir, Counter::kLinkVerifyError);
      VCACHE_LOG("link verify: error candidate=" + verify_candidate->result_key +
                 " trace=unavailable (no scratch directory)");
    }
    RecordDecision(cache_dir, Reason::kNoTempDir);
    return RunPassthrough(argv);
  }
  struct TempDirGuard {
    std::string path;
    ~TempDirGuard() { util::RemoveRecursive(path); }
  } guard{*temp_dir};
  const std::string trace_log = *temp_dir + "/trace";

  util::ProcOptions opts;
  opts.capture_stderr = true;
  // A hit replays what the link wrote to stderr; what it wrote to stdout (a
  // map with --print-map, a --trace) it cannot, so such a link is not stored.
  opts.capture_stdout = true;
  opts.env.emplace_back("VCACHE_TRACE_LOG", trace_log);
  opts.env.emplace_back(kTraceRecordsEnv, kTraceRecordsVersion);
  opts.env.emplace_back(kTraceStartEnv, TraceStartNow());
  opts.env.emplace_back("VCACHE_TRACE_FORMAT", PrepareTraceLog(trace_log) ? "mmap-v1" : "text");
  opts.env.emplace_back("LD_PRELOAD", tracer);
  if (session && config.daemon.admission && daemon::AncestorHoldsReservation()) {
    VCACHE_LOG("reserve: an enclosing vcache holds the reservation; not reserving again");
  } else if (session && config.daemon.admission) {
    const auto cost_key = ComputeCostKey("link", parsed.output, "", parsed.key_args, roots);
    session->ReserveMemory(cost_key, daemon::MemoryEstimateKb(config, cost_key, true));
    opts.on_spawn = [&](int pid) { session->CompilerSpawned(pid); };
    opts.env.emplace_back(daemon::kReservationHeldEnv, "1");
  } else if (config.daemon.admission && !config.read_only &&
             config.daemon.mode != DaemonMode::kOff) {
    VCACHE_LOG("reserve: daemon unavailable, running unreserved");
  }
  const auto link_started = std::chrono::steady_clock::now();
  const int64_t link_started_unix_ns = util::NowUnixNs();
  util::ProcResult result = util::Run(argv, opts);
  const std::string link_ms = util::MillisecondsSince(link_started);
  // Same rule as a compile: a link that dies is still a sample, and -flto's
  // figure is whatever wait4 reported for the largest waited-for child.
  if (CostRecordsWanted(config)) {
    RecordCompileCost(cache_dir, "link", parsed.output, "", parsed.key_args, roots, result);
  }

  if (!result.stdout_data.empty()) {
    ::fwrite(result.stdout_data.data(), 1, result.stdout_data.size(), stdout);
    ::fflush(stdout);
  }
  if (!result.stderr_data.empty()) {
    ::fputs(result.stderr_data.c_str(), stderr);
  }
  if (result.exit_code != 0) {
    if (verify_candidate) {
      RecordCounters(cache_dir, Counter::kCompileFailed, Counter::kLinkVerifyError);
      VCACHE_LOG("link verify: error candidate=" + verify_candidate->result_key +
                 " exit=" + std::to_string(result.exit_code) + " trace=not validated");
    } else {
      RecordCounter(cache_dir, Counter::kCompileFailed);
    }
    return result.exit_code < 0 ? 127 : result.exit_code;
  }

  // The tracer creates this when it could not record something: a write that
  // failed, or a record too long to fit in one atomic write. Either way the
  // input set is missing an entry, and an entry with a missing input is one
  // that can hit when it should not. Storing it would be worse than not
  // caching this link at all.
  const bool trace_incomplete = TraceMarkedIncomplete(trace_log);
  LinkTrace trace;
  const bool trace_parsed = !trace_incomplete &&
      ParseTraceLog(trace_log, outputs, util::CurrentDir(), &trace);
  // Whether the trace can stand for the link's inputs, decided before a
  // verification counts: a candidate that matches a link whose trace cannot
  // be stored is not shown sound.
  const bool trace_usable =
      trace_parsed && !trace.tools.empty() && trace.untraceable.empty();
  LinkDepfiles local_depfiles, canonical_depfiles;
  const bool depfiles_usable = parsed.dependency_outputs.empty() ||
      (trace_usable && ReadFreshLinkDepfiles(parsed, roots, trace_log, trace,
                                            &local_depfiles, &canonical_depfiles));
  if (verify_candidate) {
    const std::optional<bool> matches =
        depfiles_usable
            ? MatchLinkOutputs(verify_candidate->files, verify_candidate->modes, local_depfiles)
            : std::nullopt;
    const Counter counter = !matches || (*matches && !trace_usable)
                                ? Counter::kLinkVerifyError
                                : *matches ? Counter::kLinkVerified : Counter::kLinkMismatch;
    RecordCounter(cache_dir, counter);
    const std::string outcome = counter == Counter::kLinkVerified ? "verified"
                             : counter == Counter::kLinkMismatch ? "mismatch" : "error";
    VCACHE_LOG("link verify: " + outcome + " candidate=" + verify_candidate->result_key +
               " trace=" + (trace_incomplete ? "incomplete"
                            : !trace_parsed ? "unusable"
                            : trace.tools.empty() ? "no processes"
                            : !trace.untraceable.empty() ? "untraceable" : "complete"));
    if (!matches) {
      return media_failed && config.error_on_cache_media_failure ? kCacheMediaFailureExit : 0;
    }
  }
  if (trace_incomplete) {
    RecordDecision(cache_dir, Reason::kIncompleteTrace);
    return 0;
  }

  if (!trace_parsed) {
    VCACHE_LOG("link: no usable trace; not storing");
    return 0;
  }
  if (trace.tools.empty()) {
    // The tracer produced nothing about the process tree, which means it was
    // not loaded -- a statically linked linker, or a hardened loader. Storing
    // an entry whose input set may be partial would be worse than not caching.
    RecordDecision(cache_dir, Reason::kUntracedLinker);
    return 0;
  }

  if (!depfiles_usable) {
    VCACHE_LOG("link: unsupported dependency file; not storing");
    return 0;
  }
  if (!trace.untraceable.empty()) {
    VCACHE_LOG("link: " + trace.untraceable + "; not storing");
    RecordDecision(cache_dir, {Reason::kUntraceableAccess, trace.untraceable});
    return 0;
  }
  if (!result.stdout_data.empty()) {
    VCACHE_LOG("link: the link wrote to standard output, which a hit cannot replay");
    RecordDecision(cache_dir, Reason::kLinkWroteStdout);
    return 0;
  }

  if (config.read_only) {
    // The link has already run, but read-only means no sidecars or entries may
    // be written. Staging a .linkout directly would bypass Storage::writable().
    return 0;
  }

  const auto record_started = std::chrono::steady_clock::now();
  if (std::string changed; !NamedInputsUnchanged(named_digests, memo_dir, &changed)) {
    VCACHE_LOG("link: the named input " + changed + " changed during the link; not storing");
    RecordDecision(cache_dir, {Reason::kLinkInputChanged, changed});
    return 0;
  }
  LinkManifestEntry fresh;
  hash::Hasher result_hasher;
  result_hasher.UpdateDelimited(pre_key);
  result_hasher.UpdateDelimited("tools");
  // Whether a traced file keeps the link from being stored: by its digest, or
  // by `error` when it has none. Its bytes must be the ones the link read, so
  // it must not have changed since the link started. One that is gone may be
  // skipped only if the link created it and read only what it made there (an
  // intermediate: collect2's constructor table, the LTO resolution file, whose
  // next run has another random name); gone otherwise, the entry would lack
  // an input the link used.
  // The tracer records a directory it found as one, never as a read, so a read
  // that is a directory now was something else when the link read it.
  // Anything else unreadable leaves the inputs unknown.
  const auto declines = [&](const std::string& path, const std::optional<std::string>& digest,
                            int error) {
    std::string why;
    Reason reason = Reason::kLinkInputChanged;
    if (digest) {
      const std::optional<int64_t> changed = LastChangeNs(path);
      if (changed && *changed < link_started_unix_ns) return false;
      why = "changed during the link";
    } else if (InputAbsent(error)) {
      if (std::binary_search(trace.vanishable.begin(), trace.vanishable.end(), path)) {
        return false;
      }
      why = "was read by the link and is gone";
    } else if (error == EISDIR) {
      why = "was read as a file and is a directory now";
    } else {
      reason = Reason::kUnreadableSource;
      why = std::string("cannot be read: ") + std::strerror(error);
    }
    VCACHE_LOG("link: the traced input " + path + " " + why + "; not storing");
    RecordDecision(cache_dir, {reason, path});
    return true;
  };
  for (const std::string& tool : trace.tools) {
    auto digest = hash::HashFileMemoized(tool, memo_dir);
    if (declines(tool, digest, errno)) return 0;
    if (!digest) continue;
    fresh.tools.emplace_back(roots.Canonicalize(tool), *digest);
    result_hasher.UpdateDelimited(roots.Canonicalize(tool));
    result_hasher.UpdateDelimited(*digest);
  }
  // Files named on the command line are already hashed into the pre-key, so a
  // pre-key match has proved they are unchanged. Recording them again would
  // make every hit hash them a second time, which on a large link is not a
  // rounding error: libLLVM.so takes 288 inputs totalling 13 GB, and hashing
  // that set twice was half the cost of the hit. Only the spelling the pre-key
  // hashed is proved, as the tracer records it: the working directory and the
  // name as given. Another name for the same file, a library a -l search found
  // say, is recorded, as the search that found it may find another file later.
  std::vector<std::string> named;
  named.reserve(parsed.inputs.size());
  const std::string cwd = util::CurrentDir();
  for (const std::string& in : parsed.inputs) {
    named.push_back(WithoutDotSegments(!in.empty() && in.front() == '/' ? in : cwd + "/" + in));
  }
  std::sort(named.begin(), named.end());

  result_hasher.UpdateDelimited("inputs");
  for (const std::string& in : trace.inputs) {
    if (std::binary_search(named.begin(), named.end(), in)) continue;
    auto digest = hash::HashFileMemoized(in, memo_dir);
    if (declines(in, digest, errno)) return 0;
    if (!digest) continue;
    fresh.inputs.emplace_back(roots.Canonicalize(in), *digest);
    result_hasher.UpdateDelimited(roots.Canonicalize(in));
    result_hasher.UpdateDelimited(*digest);
  }
  result_hasher.UpdateDelimited("absent");
  for (const std::string& a : trace.absent) {
    fresh.absent.push_back(roots.Canonicalize(a));
    result_hasher.UpdateDelimited(roots.Canonicalize(a));
  }
  result_hasher.UpdateDelimited("dirs");
  for (const std::string& dir : trace.dirs) {
    fresh.dirs.push_back(roots.Canonicalize(dir));
    result_hasher.UpdateDelimited(roots.Canonicalize(dir));
  }
  result_hasher.UpdateDelimited("listings");
  for (const std::string& dir : trace.listed) {
    const std::optional<std::string> names = ListingDigest(dir);
    if (!names) {
      VCACHE_LOG("link: the listed directory " + dir + " cannot be listed now; not storing");
      RecordDecision(cache_dir, {Reason::kUntraceableAccess, dir});
      return 0;
    }
    fresh.listings.emplace_back(roots.Canonicalize(dir), *names);
    result_hasher.UpdateDelimited(roots.Canonicalize(dir));
    result_hasher.UpdateDelimited(*names);
  }
  // gcc's LTO compiles at link time, and writes the working directory into
  // the debug information it generates for those units: such an output holds
  // where it was linked, and serves only there.
  if (std::any_of(trace.tools.begin(), trace.tools.end(), [](const std::string& tool) {
        const std::string name = util::BaseName(tool);
        return name == "lto-wrapper" || name == "lto1";
      })) {
    fresh.place = LiteralLinkPlace(roots);
    result_hasher.UpdateDelimited("place");
    result_hasher.UpdateDelimited(fresh.place);
  }
  fresh.result_key = result_hasher.Hex();

  const std::string record_ms = util::MillisecondsSince(record_started);
  const auto outputs_started = std::chrono::steady_clock::now();
  storage::Blob out_blob;
  out_blob.stderr_text = roots.CanonicalizeText(result.stderr_data);
  AppendCostMeta(&out_blob.meta, result.max_rss_kb, result.wall_ms);
  std::vector<mode_t> output_modes;
  for (const std::string& path : outputs) {
    std::string stored_path = path;
    if (const auto dep = canonical_depfiles.find(path); dep != canonical_depfiles.end()) {
      stored_path = *temp_dir + "/depfile";
      if (!util::WriteFileAtomic(stored_path, dep->second, /*durable=*/false)) return 0;
    }
    auto digest = hash::HashFile(stored_path);
    if (!digest) {
      VCACHE_LOG("link: expected output was not produced: " + path);
      return 0;
    }
    // Content-addressed, so an output identical to one already stored costs
    // nothing to store again -- and the clone is a reflink where possible, so
    // it costs nothing in space either.
    if (disk.PutFile(*digest, kLinkOutputSuffix, stored_path) !=
        storage::DiskStorage::PutFileStatus::kStored) {
      VCACHE_LOG("link: could not stage output into the cache: " + path);
      return 0;
    }
    struct stat st;
    if (::stat(path.c_str(), &st) != 0) {
      VCACHE_LOG("link: cannot read the mode of the output " + path);
      return 0;
    }
    output_modes.push_back(st.st_mode & 07777);
    out_blob.files.push_back({path, *digest, (st.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0});
  }
  out_blob.meta += RenderOutputModes(output_modes);

  const std::string outputs_ms = util::MillisecondsSince(outputs_started);
  if (cache != nullptr) {
    storage::PutResult put = cache->Put(fresh.result_key,
                                        storage::SerializeBlob(out_blob));
    media_failed |= ReportCacheMediaErrors(put.errors, cache_dir);
    if (put.stored) {
      std::vector<LinkManifestEntry> updated{fresh};
      for (LinkManifestEntry& e : entries) {
        if (e.result_key == fresh.result_key) continue;
        if (updated.size() >= kMaxLinkManifestEntries) break;
        updated.push_back(std::move(e));
      }
      storage::Blob manifest_blob;
      manifest_blob.dep_manifest = RenderLinkManifest(updated);
      manifest_blob.has_dep_manifest = true;
      storage::PutResult mput =
          cache->Put(pre_key, storage::SerializeBlob(manifest_blob));
      if (session) session->ReleaseLease(mput.stored);
      media_failed |= ReportCacheMediaErrors(mput.errors, cache_dir);
      RecordCounter(cache_dir, Counter::kStored);
      for (const storage::BlobFile& f : out_blob.files) {
        KeepNewestLinkOutputs(&disk, f.name, roots, f.contents, config.link_outputs_per_path);
      }
      VCACHE_LOG("link stored: pre-key " + pre_key_ms + " ms, link " + link_ms +
                 " ms, inputs " + record_ms + " ms, outputs " + outputs_ms + " ms, total " +
                 util::MillisecondsSince(started) + " ms");
    } else {
      RecordCounter(cache_dir, Counter::kStoreFailed);
    }
  }

  return media_failed && config.error_on_cache_media_failure
             ? kCacheMediaFailureExit
             : 0;
}

#else  // !__linux__

// Linux only. Discovering a link's real input set depends on LD_PRELOAD
// interposition, /proc/self/exe, /proc/self/fd and dl_iterate_phdr. macOS
// blocks DYLD_INSERT_LIBRARIES for system binaries and has no /proc, so there
// is no trace, no absent set, and therefore no way to show a hit is sound --
// this is a missing mechanism, not a few calls to port.
//
// Reporting `handled = false` leaves the invocation to the compile path, which
// declines it exactly as it did before link caching existed, so behaviour on
// other platforms is identical to 1.0.x rather than merely similar.
int RunLink(const std::vector<std::string>& argv, const Config& config,
            const RootMap& roots, storage::CacheChain* cache, bool* handled) {
  (void)argv;
  (void)config;
  (void)roots;
  (void)cache;
  *handled = false;
  return 0;
}

#endif  // __linux__

}  // namespace vcache::core
