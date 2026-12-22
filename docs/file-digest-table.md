# Shared file digest memo table

`HashFileMemoized` still returns a content digest. Its memo identity is the complete
path, device, inode, size, nanosecond mtime and nanosecond ctime tuple, with the
device left out on overlayfs and FUSE. Both timestamps must be at least two seconds
old, including on a memo hit. The file is opened for reading once, by the path as
given; its identity comes from `fstat` on that descriptor, a fresh hash reads that
descriptor, and the hash is recorded only if a second `fstat` matches the first.
The open does not block, and only a regular file is looked up or read: a FIFO
fails with `EINVAL` without its bytes being taken, a device such as `/dev/zero`
too, a directory with `EISDIR`. The table and memo files are opened the same
way and refused unless regular.

## Identity

The path is the path the lookup opened, keyed absolute: a relative path is opened
as spelled and keyed joined to the current directory, and nothing else is
rewritten, so two spellings of one file are two identities that each cost a hash
once. The memo key is the BLAKE3 digest of the tag `file-digest-memo-v3`, the
path, the device, and the inode, size, mtime and ctime; a table slot holds the
five stat fields and bytes 8-15 of the key in place of the path, so one hash per
lookup covers both.

Opening once is what ties the fields to the bytes. Statting the path, hashing it,
and statting it again (up to `table-v2`) could pair one file's identity with
another's bytes when a symlink on the path moved to a second file during the hash
and back before the second stat: neither file changed, so the stats matched and
the second file's digest was memoised under the first's identity. A memo also
answered without opening the file, so a file the caller could no longer read (a
lost supplementary group leaves its ctime alone) still had a digest; now the open
fails, with its errno, as the caller's tool would.

The device is the filesystem's choice, made from `fstatfs` on the opened file and
remembered per device number by each thread:

- **overlayfs and FUSE** (podman's fuse-overlayfs, under every dc build): no device.
  Each container's mount gets a new anonymous device number, so with the device in
  the identity (`file-digest-memo-v1`, `table-v1`) the first hit of each
  translation unit in a fresh container re-hashed every header it included, and
  each container filled the table with identities that never recurred. The owner
  chose on 2026-12-13 to identify files there by path instead.
- **squashfs, erofs, iso9660, cramfs and romfs**: never memoised. An image stores
  its timestamps, and two images built reproducibly can hold different bytes in a
  file with the same inode, size and times, so no identity tells them apart.
- **Every other filesystem**: the device is part of the identity. Its device
  number is stable, and it separates two filesystems mounted in turn at one path
  that hold an inode with equal size and times.

On overlayfs and FUSE the path stands in for the device. A wrong digest there
needs a file whose contents differ from the memoised file's while its path, inode,
size, mtime and ctime all match:

- A file changed in place moves its ctime, which no caller can set: `utimensat`
  restores mtime, never ctime.
- A file created, renamed or linked onto the path after the memo was written
  has a ctime from that moment. The memo was written at least two seconds after
  the old file's ctime, so the new ctime differs unless the clock went back.
- A file from another mount at the same path (another container's image) was
  created by a separate event and must still match inode, size, mtime and ctime
  to the nanosecond. Container image layers unpacked at different times differ in
  ctime.

The residual risk is the last case when the lower layer keeps its timestamps: an
overlay or FUSE mount whose lower layer is a fixed-timestamp image (composefs,
whose metadata is an erofs image, or a squashfs lower layer) with reused inode
numbers, where two containers mount different images at one path. The overlay
reports its own filesystem type, so the image rule above does not apply through
it. On the host this was measured on, podman's store uses fuse-overlayfs over XFS
layers without composefs (`use_composefs` is unset, the default false), so lower
files carry the ctime of their unpacking.

The per-thread memory of a device's filesystem is safe for the processes that
hash: each compile, link or rustc client is a process of its own that lives for
one command, and the daemon hashes no file (it schedules, holds leases and
uploads entries). A device number reused by another mount while one client
runs is the only way the remembered answer can be stale. Linux overlayfs can
also report the underlying filesystem's device for a file that is not a
directory; that file is then classified by the underlying filesystem, whose
stable device stays in its identity, which is the conservative outcome: it can
cost a re-hash in each container, never a wrong digest.

The opposite encounter order is an accepted gap. When a client first meets an
overlay file that reports its lower filesystem's device D, `fstatfs` on that
descriptor says overlay, and D is remembered as one whose device is dropped
from the identity. A file the same client then opens directly on the lower
filesystem inherits that answer, though its own type would keep the device, or
forbid a memo (an image filesystem). Two files at one path, on mounts that
alias one device within one client process, with equal inode, size, mtime and
ctime, could then share a digest. It needs one short-lived client to reach the
same path through an overlay and through its lower filesystem. The residual
risk above is the other accepted case: two correctly classified overlay or
FUSE mounts of different fixed-metadata images. Closing either means
classifying each opened file's mount directly, or remembering by a mount
identity the kernel does not reuse, instead of by device number.

Up to `table-v2` the device was dropped everywhere, which also let two read-only
images with equal metadata answer for each other. `file-digest-memo-v3` and
`table-v3` replace both; older memos and tables are not read.

A read-only process (`VCACHE_READONLY=1`) looks memos up and writes none: it
creates no memo directory or table, maps an existing table read-only and writes
no memo file. A process whose `RLIMIT_FSIZE` is below the table's size does not
create the table, since growing a file past that limit raises `SIGXFSZ`, which
kills the process; it uses memo files instead.

## Storage and publication

`filehash/table-v3` has a 4,096-byte header page followed by 16,384 aligned
192-byte slots: 3,149,824 bytes total. The first 32 header bytes contain the
eight-byte `VCMEMO\r\n` magic, 32-bit version 3, byte-order tag `0x01020304`, header
size, slot size, slot count and a zero reserved word. Integer fields use host byte
order; mismatched byte order or layout is rejected. The remaining header page is
zero padding. The storage version is independent of cache-key versions.

Each slot has a 32-bit atomic state, a reserved word, the 48-byte identity (path
check from the key, device, inode, size, mtime, ctime), the
64-byte lowercase hex BLAKE3 content digest, a 64-byte hex BLAKE3 checksum of the
identity bytes followed by the digest, and alignment padding. The first eight hex
digits of the existing identity memo key choose a bucket; lookup and insertion
probe at most 32 adjacent slots, wrapping at the fixed capacity.

A writer claims an empty slot (state 0) using a lock-free, process-shared atomic
compare/exchange to writing (state 1). It writes identity, digest and checksum,
then publishes committed (state 2) with release ordering. When all 32 slots of
the window are taken, it claims one committed slot instead (committed to
writing), at the window position the key's fifth byte names, and publishes over
it the same way. Readers acquire the state, require the complete identity, copy
the slot, and verify digest spelling and checksum on that copy; the copy's
digest is the answer. A copy torn by a concurrent replacement fails its
checksum and reads as a miss: every published triple of identity, digest and
checksum is true, and a torn mix matches its checksum only by a hash collision.
A binary from before replacement reads the slot in place, so a replacement
racing that read can hand it a torn digest; no recorded state or key holds that
digest, so it costs a miss, never a wrong hit.
There is no resize, eviction lock or process-local mutex inherited by a fork. A
crashed writer leaves its slot in writing for good; it cannot publish a partial
entry, and replacement never takes a slot in writing. Competing fills may create
duplicate entries, which cost capacity but return the same digest.

Replacement keeps dead identities from filling the table. A regenerated header
gets a new inode and timestamps. Under `table-v1`, every header under a
container's overlay also got a new device number with each mount: a dc store,
one container per build, held eight or nine device numbers for one set of
system headers after a few builds. The full table then sent every later lookup
to a memo file: about 4,400 more system calls for dc's `Price.cpp` manifest hit
(1,094 headers), and a memo file written per header whenever an identity was new.

The creator uses exclusive creation, allocates the full file with `posix_fallocate`,
then writes the header. Other processes accept only the exact size and header.
A racing reader or a process encountering interrupted setup uses the legacy memo
path. No process repairs, truncates or rewrites an existing table. A failed setup
can leave an unusable file until normal cache trimming or clearing removes it.

## Lifetime and fallback

Each thread retains at most one mapping, replacing it when the absolute memo
directory changes. The backing pages are shared across processes and threads;
only touched pages contribute to each process's resident set. The file descriptor
closes after mapping. Forked children may use the inherited mapping because all
publication synchronization resides in shared memory.

The mapped path is enabled only on Linux ext-family, XFS, Btrfs and tmpfs storage
with lock-free 32-bit atomics and successful allocation/mapping. Other filesystems
(including network filesystems and overlayfs), platforms, permission errors,
unknown versions, truncated tables and failed mappings
use existing individual memo files or hash the input again. A window whose slots
are all in writing does too. Existing memo files
can populate a table and remain readable by old binaries. No production store
cleanup is needed for upgrade or rollback.

Checksum failure is a miss. The checksum detects torn/corrupt persisted payloads;
it does not authenticate storage against an adversary who can rewrite both payload
and checksum. Memo storage has the same trust boundary as the existing cache.
There is no fsync per entry: losing entries after a machine crash costs rehashes.
Preallocation avoids ordinary sparse-file faults, but does not make failing disks
or an external process truncating a live mapped inode safe. Cache maintenance
must remove the directory entry rather than truncate the file; the implementation
never truncates it. This is a local coherent-filesystem optimization, not support
for arbitrary external mutation of a live mapping.

Normal `--trim` removes old table names using the existing 30-day memo policy.
Live mappings continue to reference their original inode until their owning
thread exits or switches stores. New callers create another table. `--clear`
has the same mapping lifetime; retained digests remain safe because the complete
file identity and settling rules still apply. A full table replaces entries;
memory and lookup work remain bounded.

## Key compatibility

Each identity has its own memo tag and table: the device-free one
`file-digest-memo-v2` and `table-v2` (version 2), the descriptor-based one with
the device back off overlayfs and FUSE `file-digest-memo-v3` and `table-v3`
(version 3). No binary reads a memo with another identity; older tables and memo
files go at the next `--trim` after 30 days unwritten.

A wrong v2 memo, from the symlink race or from two images with equal metadata,
could have entered a C/C++ manifest state, a Rust manifest state or a Rust
result key recorded through it, and would keep serving after the memo is gone:
the state names the wrong digest for the bytes the compile read. So the change
that introduced v3 also bumped `vcache-key-v11` (C/C++ results, which feed the
C/C++ manifest key and the PCH identities), `vcache-rust-key-v8` and
`vcache-rust-manifest-v6`, and `vcache-link-v7`: link entries recorded before
could omit an input the recorder could not read, or reduce a traced `..`
lexically. Every C/C++, Rust and link entry misses once after the upgrade.
Later fixes on the same branch moved each namespace again before any release,
to versions no build had written: `vcache-key-v12`, `vcache-depscan-v7`,
`vcache-rust-key-v9` and `vcache-rust-manifest-v7` (a keyed environment
variable set to empty is no longer keyed as unset), and `vcache-link-v8`. So
no cache a build of the branch wrote under the earlier rules can answer.

A lookup copies a committed slot while a store may be replacing it, and uses
only that copy. The copy answers only if its identity is the one looked up and
its checksum is the BLAKE3 digest of its own identity and digest bytes. A copy
torn between two payloads mixes bytes of both, and passes only if the mixture
equals one whole payload -- a digest some store wrote for that identity --
or collides in BLAKE3. So a torn copy reads as a miss, and no seqlock is
needed.

The complete identity, content digest and
before/after recording checks are preserved. The settling check also applies to
reads, so a future-clock test entry or a clock rollback cannot bypass it. The
memo itself changes no result key or dependency discovery. Table representation is
versioned separately, and legacy memo paths remain unchanged.

## Measurements and validation

The control was revision `76103ca2d5a64be3822f95c1e226e9a978a3eefb`. Replays used
sunbird revision `097a9f79` with 522 host and 520 EL10 compilation commands, private
cache stores and fresh output materialization. Every measured replay was a manifest
hit with zero misses; object and depfile hashes matched the control. Initial cache
population and compiler runs were excluded. EL10's archived fixture needed ten PCHs
rebuilt for its current headers and one missing gtest include directory restored;
both implementations used that same refreshed fixture.

Twenty interleaved samples per input gave these medians. System CPU is the client
process's CPU time; syscall counts come from separate traced runs.

| Platform/input | Wall ms, before → after | System CPU ms, before → after | Memo syscalls, before → after |
|---|---:|---:|---:|
| Host small | 5.010 → 5.062 | 3.078 → 3.240 | 720 → 8 |
| Host median | 6.818 → 6.465 | 4.007 → 3.755 | 1,685 → 8 |
| Host PCH | 7.706 → 7.137 | 4.979 → 4.466 | 2,725 → 8 |
| EL10 small | 11.064 → 9.818 | 5.233 → 5.030 | 720 → 8 |
| EL10 median | 20.515 → 17.604 | 9.472 → 7.473 | 1,690 → 8 |
| EL10 PCH | 20.367 → 15.879 | 10.275 → 7.287 | 2,715 → 13 |

The last case retained one legacy memo read. Three aggregate replays at the build
wrapper's CPU cap reduced median summed client system CPU from 3.309 to 2.763
seconds on host and 4.387 to 3.173 seconds on EL10. Aggregate wall times were noisy:
host control 0.270–1.471 seconds versus table 0.279–1.484; EL10 control 4.006–4.292
versus table 2.509–7.398. These runs establish fewer syscalls and lower system CPU,
not a guaranteed whole-build wall-time improvement. Host's smallest input was
slightly slower. Individual wall-time p95 improved for the PCH cases (host
7.998 → 7.681 ms; EL10 22.283 → 17.459 ms), but not every input.

Aggregate median client user CPU was 0.977 → 1.008 seconds on host and
0.940 → 0.888 seconds on EL10. Median daemon user/system CPU was
0.180/0.310 → 0.160/0.270 seconds on host and 0.120/0.200 → 0.110/0.210 seconds
on EL10. Concurrent aggregate hits exercised shared-table reads without adding
a daemon bottleneck; the table performs no IPC or locking on those reads.

Each table allocates approximately 3 MiB on disk and shares those mapped pages
between clients. Separate process-memory samples showed roughly 50 additional
minor faults per invocation, no major faults, and peak RSS of 10.0–11.1 MiB on host
and 6.0–14.1 MiB on EL10. Control ranges were 6.0–8.2 MiB and 4.1–11.1 MiB,
respectively. These are single diagnostic samples with allocator variation, not
precise attribution of every resident page. A 65,536-slot prototype and prefaulting
were rejected because their mapping cost weakened short-process performance.

Focused tests cover incomplete publication, damaged payloads and checksums,
identity and timestamp changes, malformed/truncated headers, capacity exhaustion,
concurrent processes and threads, and removal of a live table's directory entry.
The baseline fails the table-creation assertion. Mutations that bypass publication,
checksum, identity, header, size or settling validation each fail the corresponding
assertion. The final pre-integration host gate passed 1,500 unit, 1,321 integration,
93 link-verification and 93 Anvil checks, plus the ancillary script suites.

Earlier gate attempts exposed existing daemon startup/durable-I/O timing failures.
A diagnostic trace measured a blob fsync taking 1.086 seconds against a 500 ms
Put deadline; it did not establish the cause of the separate startup failures.
Those failures remain tracked separately; this change does not alter daemon
deadlines. macOS and other fallback platforms were not runtime-tested here.

Raw logs, counter guards, output hashes, traces, memory samples and replay scripts
are retained under `/build/richard/codex-1000/vcache-83w/`, especially
`host-measurements-final/`, `el10-measurements-final/`, `summary.json`,
`mutations-final.log` and `gate-final.log`. These warm-hit measurements precede
the subsequent tracer fixes merged from `origin/fbg`; warm manifest hits do not
run the compiler or tracer. The combined revision's full gate also passed:
1,500 unit, 1,341 integration, 93 link-verification and 93 Anvil checks, plus
the ancillary suites (`gate-integrated.log`). A separate binary/tracer regression
fails table creation on the old binary and passes on the combined development
build, including restored-mtime edits, file replacement, unsettled writes,
corrupt digests and truncation between processes.

## Deployment

Anvil artifact `vcache 1.5` publishes revision
`d460a2e147d9f20beabd6590c4b622ef957dcebe` for fedora44, el10, ubuntu24, amzn2023
and dc-build. The host, EL10 and dc-build `dist/` installations match those
published binaries and tracers byte for byte. Each installed pair passed the
real compiler regression described above in its own environment.

The first publication attempt caught an independent issue in the newly merged
fork hooks: the tracer needed libpthread for `pthread_atfork` on glibc 2.17.
The corrected link adds `-pthread` and rejects unresolved symbols. The real
dc-build loader check now passes, and omitting the library fails the link gate.
The full host gate also passed again after this fix. Evidence is retained in
`tracer-dc-check.log`, `gate-tracer-link.log`, `publish-final.log`,
`deploy-final.log` and `installed-final-{host,el10,dc-build}.log` under the
scratch directory above. Link-verification soak settings were preserved.
