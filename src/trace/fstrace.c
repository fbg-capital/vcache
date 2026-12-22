/* SPDX-FileCopyrightText: 2026 Unto Labs
 * SPDX-License-Identifier: Apache-2.0
 *
 * LD_PRELOAD file-access tracer for link steps, and for the C/C++ compiles a
 * manifest state is recorded from.
 *
 * A link has no -E equivalent, so the only way to learn its true input set is
 * to watch it. A compile has a depfile, which names what it read but not what
 * the preprocessor looked for and did not find. This records both halves of
 * the dependency question:
 *
 *   R  a path found, not a directory: opened, or stat'd -- its CONTENT is an
 *                                                       input
 *   M  a path probed and not found (ENOENT, ENOTDIR) -- its ABSENCE is an input;
 *                                                       "x/" when the call took
 *                                                       only a directory
 *   P  an executable that ran                       -- part of the toolchain
 *   L  a shared object a process that ran loaded    -- part of the toolchain
 *   W  a path opened for writing                    -- an output; a C/C++
 *                                                       manifest drops it, the
 *                                                       link cache keeps it as
 *                                                       an input all the same
 *   C  a path the call that opened it created       -- a reader may excuse
 *                                                       its absence afterwards
 *   N  as R, for a file changed since the run began -- not content from
 *                                                       before the run
 *   D  a directory that was found                   -- it must stay one
 *   E  a directory that was listed                  -- its names are an input
 *   S  a search candidate passed over, absent       -- the loader's or exec's
 *                                                       search; its ABSENCE is
 *                                                       an input of a link
 *   H  the process records every kind above         -- one per P
 *   U  a call whose outcome no record states        -- the trace cannot
 *                                                       describe the inputs
 *   Q  a path resolved in a way no record states    -- likewise, whatever the
 *                                                       path names
 *
 * The second is the half a "record what was read" manifest cannot express, and
 * it is what makes a later hit unsound: -lfoo resolves to /usr/lib/libfoo.so
 * only because /opt/lib/libfoo.so was absent, so a manifest that records only
 * what it read will happily hit after someone installs the latter.
 *
 * Processes announce themselves from a constructor rather than by interposing
 * exec*. glibc's execvp calls execve internally without crossing the PLT, so
 * exec interposition sees only some of the tree: measured on one LTO link, it
 * caught 3 of the 11 distinct executables, while the constructor caught all 11.
 *
 * Writes go out through raw syscalls so tracing never re-enters our own hooks.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <link.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "format.h"

static int log_fd = -1;

/* Records must fit in one publication. A path is bounded by PATH_MAX, but the tracer
   also sees strings that merely occupy a path argument, so the bound is
   enforced rather than assumed. */
#define VCACHE_RECORD_MAX VCACHE_TRACE_RECORD_MAX

static int log_init_state;
static int log_init_lost_record;
enum trace_mode { VCACHE_TRACE_TEXT, VCACHE_TRACE_MAPPED, VCACHE_TRACE_REFUSED };
static enum trace_mode trace_mode;
static struct vcache_trace_header *trace_header;

/* Initial-exec TLS avoids a loader allocation from inside an interposed call.
   The library is loaded by LD_PRELOAD, before application threads exist. */
static __thread struct {
  volatile sig_atomic_t pid;
  volatile sig_atomic_t emitting;
  volatile sig_atomic_t fork_pending;
  /* Inside announce_loaded_objects, whose records must not start another. */
  volatile sig_atomic_t announcing;
  char *chunk;
  uint32_t offset;
} trace_thread __attribute__((tls_model("initial-exec")));

static int loader_scan_lock;

#ifdef VCACHE_TRACE_TEST_HOOK
extern int vcache_trace_test_phase(const char *phase);
#define TRACE_PHASE(phase) vcache_trace_test_phase(phase)
#else
#define TRACE_PHASE(phase) 0
#endif

/* VCACHE_TRACE_LOG, or NULL when tracing is off. A relative name counts as
   unset: the log and its marker would land in whatever directory each process
   of the tree is in when it first records. Read once, by the constructor's P
   record, and kept: a process that later unsets or clears its environment
   must still be able to mark its trace incomplete. */
static char log_name[PATH_MAX];
static int log_name_state;  /* 0 unread, 1 in log_name, 2 tracing off */

static const char *log_path(void) {
  if (log_name_state == 0) {
    const char *p = getenv("VCACHE_TRACE_LOG");
    size_t n = p != NULL ? strlen(p) : 0;
    if (p != NULL && p[0] == '/' && n < sizeof log_name) {
      memcpy(log_name, p, n + 1);
      log_name_state = 1;
    } else {
      log_name_state = 2;
    }
  }
  return log_name_state == 1 ? log_name : NULL;
}

static void mark_incomplete(void);

static int ensure_log(void) {
  int state = __atomic_load_n(&log_init_state, __ATOMIC_ACQUIRE);
  if (state == -1) return log_fd >= 0 && trace_mode != VCACHE_TRACE_REFUSED;
  const int pid = (int)syscall(SYS_getpid);
  if ((state != 0 && state == pid) ||
      !__atomic_compare_exchange_n(&log_init_state, &state, pid, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    __atomic_store_n(&log_init_lost_record, 1, __ATOMIC_RELEASE);
    if (__atomic_load_n(&log_init_state, __ATOMIC_ACQUIRE) == -1) mark_incomplete();
    return 0;
  }
  const char *p = log_path();
  if (p == NULL) {
    log_fd = -2;
    __atomic_store_n(&log_init_state, -1, __ATOMIC_RELEASE);
    return 0;
  }
  const char *format = getenv("VCACHE_TRACE_FORMAT");
  const int requested = format != NULL && strcmp(format, "mmap-v1") == 0;
  trace_mode = requested ? VCACHE_TRACE_REFUSED : VCACHE_TRACE_TEXT;
  log_fd = TRACE_PHASE("log-open") ? -1 :
      (int)syscall(SYS_openat, AT_FDCWD, p, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  struct vcache_trace_header header;
  long got = -1;
  if (log_fd >= 0) {
    do { got = syscall(SYS_read, log_fd, &header, sizeof header); }
    while (got < 0 && errno == EINTR);
  }
  if (got >= 8 && memcmp(header.magic, vcache_trace_header_v1.magic, 8) == 0) {
    trace_mode = VCACHE_TRACE_REFUSED;
#if defined(__LP64__) && defined(SYS_mmap) && defined(SYS_fallocate)
    struct stat info;
    if (got == sizeof header && __atomic_always_lock_free(4, 0) &&
        memcmp(&header, &vcache_trace_header_v1, 32) == 0 &&
        memcmp(header.padding, vcache_trace_header_v1.padding, sizeof header.padding) == 0 &&
        syscall(SYS_fstat, log_fd, &info) == 0 && info.st_size >= VCACHE_TRACE_HEADER_BYTES) {
      void *mapped = TRACE_PHASE("header-map") ? MAP_FAILED :
          (void *)syscall(SYS_mmap, NULL, VCACHE_TRACE_HEADER_BYTES,
                          PROT_READ | PROT_WRITE, MAP_SHARED, log_fd, 0);
      if (mapped != MAP_FAILED) {
        trace_header = mapped;
        if (requested) trace_mode = VCACHE_TRACE_MAPPED;
      }
    }
#endif
  } else if (!requested && log_fd >= 0) {
    if (syscall(SYS_fcntl, log_fd, F_SETFL, O_APPEND) != 0) log_fd = -2;
  }
  __atomic_store_n(&log_init_state, -1, __ATOMIC_RELEASE);
  if (log_fd < 0 || trace_mode == VCACHE_TRACE_REFUSED ||
      __atomic_load_n(&log_init_lost_record, __ATOMIC_ACQUIRE)) mark_incomplete();
  return log_fd >= 0 && trace_mode != VCACHE_TRACE_REFUSED;
}

/* What one write of the record returned, past EINTR: `n` when it all landed. */
static long write_once(const char *buf, size_t n) {
  for (;;) {
    long r = syscall(SYS_write, log_fd, buf, n);
    if (r < 0 && errno == EINTR) continue;
    return r;
  }
}

static int write_whole(const char *buf, size_t n) {
  return write_once(buf, n) == (long)n;
}

/* Set once any record finds a finite soft RLIMIT_FSIZE; from then on every
   record of the process goes through the lock below. A record that read an
   infinite limit while another thread had lifted it would otherwise write
   after that thread put the program's limit back. */
static int fsize_limit_seen;

/* The pid holding the window (lift, write, restore), or 0. The limit is
   process-wide: a second thread lifting inside the window would read the
   lifted value as the program's and restore that. A fork() child puts the
   program's limit back from an atfork handler (see fsize_before_fork). A child
   that a raw clone made inside a window finds its parent's pid at its first
   record and takes the lock over; in a new PID namespace its pid can equal the
   holder's, and it waits out the bound instead. A CLONE_VM child that is not a
   thread can take it over too and break the exclusion: a vfork child making
   hooked calls before exec, which POSIX leaves undefined and glibc's
   posix_spawn child never does. */
static int fsize_lock;

/* The open window, for a child that takes it over: the program's limit, and
   the lifted one the child's copy of the limits still holds if it was made
   after the lift. Accessed atomically, so the compiler keeps stores that only
   another process (the child) reads. A child that posix_spawn or a raw clone
   made inside the window keeps the lifted limit if it execs before it records,
   or if its memory was copied after the window closed: the kernel copies the
   limits first. */
static int fsize_window_open;
static struct rlimit64 fsize_window_program_limit;
static struct rlimit64 fsize_window_lifted;

/* A window lasts a few syscalls. A wait this long is a holder that cannot run,
   such as one starved by a real-time spinner on its CPU, so the record is
   written without lifting instead of hanging the program. */
#define VCACHE_FSIZE_LOCK_WAIT_NS 1000000000LL

/* Kept free under a finite limit: other processes append between the size
   read and the write, and a write that crosses the limit is cut short. */
#define VCACHE_FSIZE_MARGIN (16 * VCACHE_RECORD_MAX)

/* The kernel's sigset, large enough for every Linux ABI's _NSIG. */
struct kernel_sigset {
  uint64_t bits[2];
};
#define VCACHE_KERNEL_SIGSET_BYTES (_NSIG / 8)

static int prlimit_fsize(const struct rlimit64 *next, struct rlimit64 *now) {
  return (int)syscall(SYS_prlimit64, 0, RLIMIT_FSIZE, next, now);
}

static void store_rlimit(struct rlimit64 *to, const struct rlimit64 *from) {
  __atomic_store_n(&to->rlim_cur, from->rlim_cur, __ATOMIC_RELAXED);
  __atomic_store_n(&to->rlim_max, from->rlim_max, __ATOMIC_RELAXED);
}

static struct rlimit64 load_rlimit(const struct rlimit64 *from) {
  struct rlimit64 value = {__atomic_load_n(&from->rlim_cur, __ATOMIC_RELAXED),
                           __atomic_load_n(&from->rlim_max, __ATOMIC_RELAXED)};
  return value;
}

static void fsize_take_over_window(void) {
  if (!__atomic_load_n(&fsize_window_open, __ATOMIC_ACQUIRE)) return;
  __atomic_store_n(&fsize_window_open, 0, __ATOMIC_RELAXED);
  const struct rlimit64 lifted = load_rlimit(&fsize_window_lifted);
  const struct rlimit64 program_limit = load_rlimit(&fsize_window_program_limit);
  struct rlimit64 now;
  if (prlimit_fsize(NULL, &now) == 0 && now.rlim_cur == lifted.rlim_cur &&
      now.rlim_max == lifted.rlim_max) {
    prlimit_fsize(&program_limit, NULL);
  }
}

static long long monotonic_ns(void) {
  struct timespec now = {0, 0};
  syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &now);
  return (long long)now.tv_sec * 1000000000LL + now.tv_nsec;
}

/* 1 when the lock was taken, 0 when the wait ran out. */
static int fsize_lock_acquire(int self_pid) {
  long long deadline_ns = -1;
  for (unsigned yields = 0;; ++yields) {
    int holder = 0;
    if (__atomic_compare_exchange_n(&fsize_lock, &holder, self_pid, 0, __ATOMIC_ACQUIRE,
                                    __ATOMIC_RELAXED)) {
      return 1;
    }
    if (holder != self_pid &&
        __atomic_compare_exchange_n(&fsize_lock, &holder, self_pid, 0, __ATOMIC_ACQUIRE,
                                    __ATOMIC_RELAXED)) {
      fsize_take_over_window();
      return 1;
    }
    if (yields % 64 == 0) {
      long long now_ns = monotonic_ns();
      if (deadline_ns < 0) {
        deadline_ns = now_ns + VCACHE_FSIZE_LOCK_WAIT_NS;
      } else if (now_ns >= deadline_ns) {
        return 0;
      }
    }
    syscall(SYS_sched_yield);
  }
}

static void fsize_lock_release(int self_pid) {
  int holder = self_pid;
  __atomic_compare_exchange_n(&fsize_lock, &holder, 0, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

/* fork() copies the limits and the memory at different moments while other
   threads run, so a child made during a window can hold the lifted limit with
   a memory that already says the window closed; other threads' stores can
   even be missing from it, so no window count or flag can confirm the lift.
   The forking thread's own stores are always there. So fork's prepare step
   reads the program's limit under the lock, when no window has it lifted, and
   the child puts that limit back if its own copy is the lifted form of it. A
   program thread that raises its soft limit to the hard one during the fork
   leaves the child the limit from before, which is one outcome of that race.
   The lock is held only for the read: held across fork it would invert with
   glibc's atfork lock, which a thread holds with signals open while its
   handler records. The reading is a seqlock written under the lock, so a child
   copied mid-write by a concurrent fork falls back to the window it finds. A
   prepare whose wait ran out leaves the previous reading. */
static unsigned fsize_fork_reading_seq;
static int fsize_fork_program_limit_known;
static struct rlimit64 fsize_fork_program_limit;

static void fsize_before_fork(void) {
  if (!__atomic_load_n(&fsize_limit_seen, __ATOMIC_SEQ_CST)) return;
  struct kernel_sigset all_signals, program_mask;
  memset(&all_signals, 0xff, sizeof all_signals);
  memset(&program_mask, 0, sizeof program_mask);
  const int has_blocked_signals =
      syscall(SYS_rt_sigprocmask, SIG_SETMASK, &all_signals, &program_mask,
              VCACHE_KERNEL_SIGSET_BYTES) == 0;
  const int self_pid = (int)syscall(SYS_getpid);
  if (fsize_lock_acquire(self_pid)) {
    struct rlimit64 program_limit;
    const int is_read = prlimit_fsize(NULL, &program_limit) == 0;
    __atomic_fetch_add(&fsize_fork_reading_seq, 1, __ATOMIC_SEQ_CST);
    if (is_read) store_rlimit(&fsize_fork_program_limit, &program_limit);
    __atomic_store_n(&fsize_fork_program_limit_known, is_read, __ATOMIC_RELAXED);
    __atomic_fetch_add(&fsize_fork_reading_seq, 1, __ATOMIC_SEQ_CST);
    fsize_lock_release(self_pid);
  }
  if (has_blocked_signals) {
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &program_mask, NULL, VCACHE_KERNEL_SIGSET_BYTES);
  }
}

/* 1 when the child's copy of memory holds a whole reading from a prepare. */
static int fsize_load_fork_reading(struct rlimit64 *program_limit) {
  const unsigned seq = __atomic_load_n(&fsize_fork_reading_seq, __ATOMIC_SEQ_CST);
  if ((seq & 1) != 0 || !__atomic_load_n(&fsize_fork_program_limit_known, __ATOMIC_RELAXED)) {
    return 0;
  }
  *program_limit = load_rlimit(&fsize_fork_program_limit);
  return __atomic_load_n(&fsize_fork_reading_seq, __ATOMIC_SEQ_CST) == seq;
}

static void trace_after_fork_in_child(void) {
  const int saved = errno;
  if (trace_thread.emitting) {
    /* A handler may return into an interrupted emitter with live pointers
       into its inherited chunk. Keep that mapping, but refuse this trace. */
    trace_thread.pid = (int)syscall(SYS_getpid);
    mark_incomplete();
  } else {
    /* A child in a new PID namespace can have the parent's numeric PID. */
    trace_thread.pid = 0;
  }
  trace_thread.fork_pending = 0;
  trace_thread.announcing = 0;
  /* A thread of the parent that was announcing does not exist here. */
  __atomic_store_n(&loader_scan_lock, 0, __ATOMIC_RELEASE);
  errno = saved;
}

static void after_fork_in_child(void) {
  trace_after_fork_in_child();
  struct rlimit64 program_limit, now;
  if (fsize_load_fork_reading(&program_limit)) {
    if (program_limit.rlim_cur < program_limit.rlim_max && prlimit_fsize(NULL, &now) == 0 &&
        now.rlim_cur == program_limit.rlim_max && now.rlim_max == program_limit.rlim_max) {
      prlimit_fsize(&program_limit, NULL);
    }
  } else if (__atomic_load_n(&fsize_lock, __ATOMIC_ACQUIRE) != 0) {
    fsize_take_over_window();
  }
  __atomic_store_n(&fsize_window_open, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&fsize_lock, 0, __ATOMIC_RELEASE);
}

/* Room under `limit` for `n` more bytes and the margin; an unknown size counts
   as room, since a failed write is still caught. */
static int has_room(size_t n, rlim64_t limit) {
  if (limit == RLIM64_INFINITY) return 1;
  long log_size = syscall(SYS_lseek, log_fd, 0, SEEK_END);
  return log_size < 0 || (uint64_t)log_size + n + VCACHE_FSIZE_MARGIN <= limit;
}

/* write_whole for a caller that has blocked every signal, saving the program's
   mask in `program_mask` (NULL when blocking failed). A SIGXFSZ that this
   write's EFBIG raised is then pending on this thread, and is taken back
   unless the program's own mask blocks it too, when it may be the program's. */
static int write_whole_unsignalled(const char *buf, size_t n,
                                   const struct kernel_sigset *program_mask) {
  long r = write_once(buf, n);
  if (r == (long)n) return 1;
  const uint64_t xfsz_bit = 1ULL << (SIGXFSZ - 1);
  if (r < 0 && errno == EFBIG && program_mask != NULL &&
      (program_mask->bits[0] & xfsz_bit) == 0) {
    const struct kernel_sigset xfsz_only = {{xfsz_bit, 0}};
    const struct timespec no_wait = {0, 0};
    syscall(SYS_rt_sigtimedwait, &xfsz_only, NULL, &no_wait, VCACHE_KERNEL_SIGSET_BYTES);
  }
  return 0;
}

/* A program may lower its soft RLIMIT_FSIZE to inject write failures, and the
   log is usually past it already. The kernel would then fail every append
   with EFBIG and raise SIGXFSZ, killing a program that left it at the default,
   or cut a record that straddles the limit short. So the soft limit is lifted
   to the hard one before the write rather than after a failure, and the
   program's value is put back after it. Its own writes in other threads see
   the lifted limit for that window. Every signal is blocked across it, so no
   handler can run, longjmp out or park the thread while it holds the lock.
   A record with no room under the limit in force is dropped unwritten.
   1 when the whole record landed. */
static int append_record(const char *buf, size_t n) {
  struct rlimit64 program_limit;
  if (!__atomic_load_n(&fsize_limit_seen, __ATOMIC_SEQ_CST)) {
    if (prlimit_fsize(NULL, &program_limit) != 0) return write_whole(buf, n);
    if (program_limit.rlim_cur == RLIM64_INFINITY &&
        !__atomic_load_n(&fsize_limit_seen, __ATOMIC_SEQ_CST)) {
      return write_whole(buf, n);
    }
    __atomic_store_n(&fsize_limit_seen, 1, __ATOMIC_SEQ_CST);
  }

  struct kernel_sigset all_signals, program_mask;
  memset(&all_signals, 0xff, sizeof all_signals);
  memset(&program_mask, 0, sizeof program_mask);
  const int has_blocked_signals =
      syscall(SYS_rt_sigprocmask, SIG_SETMASK, &all_signals, &program_mask,
              VCACHE_KERNEL_SIGSET_BYTES) == 0;
  const struct kernel_sigset *blocked_from = has_blocked_signals ? &program_mask : NULL;
  int self_pid = (int)syscall(SYS_getpid);
  int owns_lock = fsize_lock_acquire(self_pid);
  int written = 0;
  if (prlimit_fsize(NULL, &program_limit) != 0) {
    written = write_whole_unsignalled(buf, n, blocked_from);
  } else if (!owns_lock || program_limit.rlim_cur == RLIM64_INFINITY ||
             program_limit.rlim_cur >= program_limit.rlim_max) {
    if (has_room(n, program_limit.rlim_cur)) {
      written = write_whole_unsignalled(buf, n, blocked_from);
    }
  } else {
    const struct rlimit64 lifted = {program_limit.rlim_max, program_limit.rlim_max};
    store_rlimit(&fsize_window_program_limit, &program_limit);
    store_rlimit(&fsize_window_lifted, &lifted);
    __atomic_store_n(&fsize_window_open, 1, __ATOMIC_RELEASE);
    if (prlimit_fsize(&lifted, &program_limit) == 0) {
      store_rlimit(&fsize_window_program_limit, &program_limit);
      if (has_room(n, lifted.rlim_cur)) written = write_whole_unsignalled(buf, n, blocked_from);
      struct rlimit64 during;
      if (prlimit_fsize(&program_limit, &during) == 0 &&
          (during.rlim_cur != lifted.rlim_cur || during.rlim_max != lifted.rlim_max)) {
        /* The program set its own limit inside the window; that one stands. */
        prlimit_fsize(&during, NULL);
      }
    } else if (has_room(n, program_limit.rlim_cur)) {
      written = write_whole_unsignalled(buf, n, blocked_from);
    }
    __atomic_store_n(&fsize_window_open, 0, __ATOMIC_RELEASE);
  }
  if (owns_lock) fsize_lock_release(self_pid);
  if (has_blocked_signals) {
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &program_mask, NULL, VCACHE_KERNEL_SIGSET_BYTES);
  }
  return written;
}

/* A "!" line, which readers refuse the whole log on. It starts with a newline
   of its own: a torn record has none, and "R\t/x/ab!" would read as a record. */
static void write_incomplete_sentinel(void) {
  if (!ensure_log() || trace_mode != VCACHE_TRACE_TEXT) return;
  append_record("\n!\n", 3);
}

/* A lost record is not a lost log line: it is an input missing from the set
   that decides whether a later hit is sound. So any failure to record is made
   loud by creating "<log>.incomplete", which the caller checks before storing
   an entry. A marker whose name does not fit, or that its directory refuses,
   would leave the log looking whole -- possibly with other processes' P
   records in it -- so the shared flag or text sentinel is its backstop. */
static void mark_incomplete(void) {
  if (__atomic_load_n(&log_init_state, __ATOMIC_ACQUIRE) != -1) {
    __atomic_store_n(&log_init_lost_record, 1, __ATOMIC_RELEASE);
    if (!ensure_log()) return;
  }
  if (trace_header != NULL) {
    __atomic_store_n(&trace_header->incomplete, 1, __ATOMIC_RELEASE);
  } else if (trace_mode != VCACHE_TRACE_TEXT && log_fd >= 0) {
    const uint32_t incomplete = 1;
    /* The header was allocated by the parent, so this does not need another
       block even when extent allocation or header mapping failed. */
    struct kernel_sigset blocked = {{1ULL << (SIGXFSZ - 1), 0}}, previous = {{0, 0}};
    const int masked = syscall(SYS_rt_sigprocmask, SIG_BLOCK, &blocked, &previous,
                                VCACHE_KERNEL_SIGSET_BYTES) == 0;
    long result;
    do { result = syscall(SYS_pwrite64, log_fd, &incomplete, sizeof incomplete, 36); }
    while (result < 0 && errno == EINTR);
    const int write_error = result < 0 ? errno : 0;
    /* A child can exec under a hard size limit below the flag's offset.
       Revoking read permission survives both that limit and failed mmap. */
    if (result != sizeof incomplete) syscall(SYS_fchmod, log_fd, 0);
    if (masked) {
      if (write_error == EFBIG && !(previous.bits[0] & blocked.bits[0])) {
        const struct timespec no_wait = {0, 0};
        syscall(SYS_rt_sigtimedwait, &blocked, NULL, &no_wait, VCACHE_KERNEL_SIGSET_BYTES);
      }
      syscall(SYS_rt_sigprocmask, SIG_SETMASK, &previous, NULL, VCACHE_KERNEL_SIGSET_BYTES);
    }
  }
  const char *log = log_path();
  if (log == NULL) return;
  if (trace_mode != VCACHE_TRACE_TEXT && log_fd < 0) {
    syscall(SYS_fchmodat, AT_FDCWD, log, 0);
  }
  static const char suffix[] = ".incomplete";
  char marker[PATH_MAX];
  size_t n = strlen(log);
  if (n + sizeof suffix <= sizeof marker) {
    memcpy(marker, log, n);
    memcpy(marker + n, suffix, sizeof suffix);
    int fd = TRACE_PHASE("marker") ? -1 :
        (int)syscall(SYS_openat, AT_FDCWD, marker, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0) { syscall(SYS_close, fd); return; }
  }
  if (trace_mode == VCACHE_TRACE_TEXT) write_incomplete_sentinel();
}

static int allocate_trace_chunk(uint64_t offset) {
#if defined(__LP64__) && defined(SYS_fallocate)
  struct kernel_sigset blocked = {{1ULL << (SIGXFSZ - 1), 0}}, previous = {{0, 0}};
  if (syscall(SYS_rt_sigprocmask, SIG_BLOCK, &blocked, &previous,
              VCACHE_KERNEL_SIGSET_BYTES) != 0) return 0;
  long result;
  do {
    result = TRACE_PHASE("allocate") ? -1 :
        syscall(SYS_fallocate, log_fd, 0, offset, (uint64_t)VCACHE_TRACE_CHUNK_BYTES);
  } while (result < 0 && errno == EINTR);
  if (result < 0 && errno == EFBIG && !(previous.bits[0] & blocked.bits[0])) {
    const struct timespec no_wait = {0, 0};
    syscall(SYS_rt_sigtimedwait, &blocked, NULL, &no_wait, VCACHE_KERNEL_SIGSET_BYTES);
  }
  syscall(SYS_rt_sigprocmask, SIG_SETMASK, &previous, NULL, VCACHE_KERNEL_SIGSET_BYTES);
  return result == 0;
#else
  return 0;
#endif
}

static int append_mapped_record(const char *buf, uint32_t length) {
#if defined(__LP64__) && defined(SYS_mmap)
  if (__atomic_load_n(&trace_header->incomplete, __ATOMIC_ACQUIRE)) return 0;
  const uint32_t bytes = (4 + length + 7) & ~7U;
  if (trace_thread.chunk == NULL || trace_thread.offset > VCACHE_TRACE_CHUNK_BYTES - bytes) {
    uint32_t chunk = __atomic_load_n(&trace_header->reserved_chunks, __ATOMIC_ACQUIRE);
    do {
      if (chunk >= VCACHE_TRACE_MAX_CHUNKS) return 0;
    } while (!__atomic_compare_exchange_n(&trace_header->reserved_chunks, &chunk, chunk + 1,
                                          0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    if (TRACE_PHASE("reserved")) return 0;
    const uint64_t offset = VCACHE_TRACE_HEADER_BYTES + (uint64_t)chunk * VCACHE_TRACE_CHUNK_BYTES;
    if (!allocate_trace_chunk(offset)) return 0;
    if (TRACE_PHASE("allocated")) return 0;
    void *mapped = TRACE_PHASE("chunk-map") ? MAP_FAILED :
        (void *)syscall(SYS_mmap, NULL, VCACHE_TRACE_CHUNK_BYTES,
                        PROT_READ | PROT_WRITE, MAP_SHARED, log_fd, offset);
    if (mapped == MAP_FAILED) return 0;
    if (trace_thread.chunk != NULL) {
      syscall(SYS_munmap, trace_thread.chunk, VCACHE_TRACE_CHUNK_BYTES);
    }
    trace_thread.chunk = mapped;
    trace_thread.offset = VCACHE_TRACE_CHUNK_HEADER_BYTES;
  }
  uint32_t *state = (uint32_t *)trace_thread.chunk;
  __atomic_store_n(state, VCACHE_TRACE_CHUNK_WRITING, __ATOMIC_SEQ_CST);
  if (TRACE_PHASE("writing")) return 0;
  uint32_t *record = (uint32_t *)(trace_thread.chunk + trace_thread.offset);
  __atomic_store_n(record, length | VCACHE_TRACE_RECORD_WRITING, __ATOMIC_SEQ_CST);
  if (TRACE_PHASE("record-start")) return 0;
#ifdef VCACHE_TRACE_TEST_HOOK
  memcpy((char *)record + 4, buf, length / 2);
  if (TRACE_PHASE("payload-half")) return 0;
  memcpy((char *)record + 4 + length / 2, buf + length / 2, length - length / 2);
#else
  memcpy((char *)record + 4, buf, length);
#endif
  if (TRACE_PHASE("payload")) return 0;
  __atomic_store_n(record, length, __ATOMIC_RELEASE);
  if (TRACE_PHASE("record-commit")) return 0;
  trace_thread.offset += bytes;
  __atomic_store_n(state, VCACHE_TRACE_CHUNK_COMMITTED, __ATOMIC_RELEASE);
  return 1;
#else
  return 0;
#endif
}

/* The working directory, written to `out` with a trailing '/', and its length;
   0 when the kernel cannot name it as a path: removed, or outside this
   process's root, which it spells "(unreachable)/...". */
static size_t cwd_prefix(char *out, size_t size) {
  long n = syscall(SYS_getcwd, out, size - 1);
  if (n <= 1 || out[0] != '/') return 0;
  size_t used = (size_t)n - 1;
  if (out[used - 1] != '/') out[used++] = '/';
  return used;
}

/* glibc declares the path of statx, fstatat and friends nonnull, though the
   kernel takes NULL with AT_EMPTY_PATH and Rust's File::metadata passes it.
   A compiler drops a NULL test on a parameter so declared (el10's glibc 2.39
   headers, gcc 16); hiding where the pointer came from keeps every test below. */
static const char *maybe_null(const char *path) {
  __asm__("" : "+r"(path));
  return path;
}

static void emit_record(char kind, const char *path) {
  path = maybe_null(path);
  if (path == NULL || *path == '\0') return;
  if (!ensure_log()) return;
  if (trace_header != NULL && __atomic_load_n(&trace_header->incomplete, __ATOMIC_ACQUIRE)) return;

  char buf[VCACHE_RECORD_MAX];
  size_t n = 0;
  buf[n++] = kind;
  buf[n++] = '\t';
  const size_t path_begin = n;
  if (*path != '/') {
    /* A relative path names a file in the directory this process is in now,
       which no reader can know: the whole tree appends to one log, and any
       process may have changed directory since it started. glibc changes it
       off the PLT too (fts, ftw, posix_spawn), so the directory is asked for
       on every record rather than remembered. */
    size_t used = cwd_prefix(buf + n, sizeof buf - n);
    if (used == 0) {
      mark_incomplete();
      return;
    }
    n += used;
  }
  const char *q = path;
  for (; *q != '\0' && n < sizeof buf - 1; ++q) buf[n++] = *q;
  if (memchr(buf + path_begin, '\n', n - path_begin) != NULL ||
      memchr(buf + path_begin, '\t', n - path_begin) != NULL) {
    /* The line protocol cannot represent these bytes. Substitution would
       name a different file and make later validation unsound. */
    mark_incomplete();
    return;
  }
  if (*q != '\0') {
    /* Truncating would record a path that is not the one that was touched,
       and validating it later would check the wrong file. Drop the record and
       say so instead. */
    mark_incomplete();
    return;
  }
  buf[n++] = '\n';

  /* In text mode, one record is one write. The process tree appends to one regular
     file, where O_APPEND makes each write land whole and contiguous; a second
     write for the rest of a short one can land after another process's record
     and tear both. So a short write is a lost record, and is made loud. */
  if (!(trace_mode == VCACHE_TRACE_MAPPED ? append_mapped_record(buf, (uint32_t)n)
                                        : append_record(buf, n))) {
    mark_incomplete();
  }
}

static int extended_records;
static void announce_new_objects(void);

static void emit(char kind, const char *path) {
  if (extended_records) announce_new_objects();
  if (__atomic_load_n(&log_init_state, __ATOMIC_ACQUIRE) == -1 &&
      trace_mode == VCACHE_TRACE_TEXT) {
    emit_record(kind, path);
    return;
  }
  if (trace_thread.fork_pending) {
    mark_incomplete();
    return;
  }
  const int pid = (int)syscall(SYS_getpid);
  if (trace_thread.pid != pid) {
    struct kernel_sigset all_signals, previous;
    memset(&all_signals, 0xff, sizeof all_signals);
    if (syscall(SYS_rt_sigprocmask, SIG_SETMASK, &all_signals, &previous,
                VCACHE_KERNEL_SIGSET_BYTES) != 0) {
      mark_incomplete();
      return;
    }
    const int interrupted = trace_thread.emitting;
    if (interrupted) {
      trace_thread.pid = pid;
      mark_incomplete();
    } else if (trace_thread.pid != pid) {
      char *inherited = trace_thread.chunk;
      trace_thread.chunk = NULL;
      trace_thread.offset = 0;
      trace_thread.pid = pid;
      if (inherited != NULL) syscall(SYS_munmap, inherited, VCACHE_TRACE_CHUNK_BYTES);
    }
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &previous, NULL, VCACHE_KERNEL_SIGSET_BYTES);
    if (interrupted) return;
  }
  if (trace_thread.emitting) {
    mark_incomplete();
    return;
  }
  trace_thread.emitting = 1;
  emit_record(kind, path);
  trace_thread.emitting = 0;
}

/* Set when this process was started with VCACHE_TRACE_RECORDS=2, as vcache
   starts what it traces: the records of a reader that knows C, N, E, S, H, U
   and Q, a D for any directory found, an M for ENOTDIR and "x/" probes.
   Without it the tracer writes the records it wrote before those existed --
   R, M for ENOENT only, P, L, W, and D for a listed directory -- which a
   reader that refuses an unknown kind (sunbird's test audit) still accepts.
   Read once at load, as the log name is. */
static int extended_records;

/* VCACHE_TRACE_START: when the traced run began, in nanoseconds of the coarse
   realtime clock the kernel stamps files with; 0 when unknown. A file whose
   ctime is not before it may hold what the run wrote, and is read as N. */
static long long trace_start_ns;

static long long ctime_ns(const struct stat *st) {
  return (long long)st->st_ctim.tv_sec * 1000000000LL + st->st_ctim.tv_nsec;
}

/* Whether a file with this ctime changed after the run began. Unknown counts
   as before: an N excuses what an R does not. */
static int changed_in_run(long long changed_ns) {
  return trace_start_ns > 0 && changed_ns >= trace_start_ns;
}

/* `path` with a "/" after it, so a reader checks for a directory there. */
static void emit_directory_probe(char kind, const char *path) {
  path = maybe_null(path);
  if (path == NULL) return;
  char buf[VCACHE_RECORD_MAX];
  size_t n = strlen(path);
  if (n > 0 && path[n - 1] == '/') { emit(kind, path); return; }
  if (n + 2 > sizeof buf) { mark_incomplete(); return; }
  memcpy(buf, path, n);
  buf[n] = '/';
  buf[n + 1] = '\0';
  emit(kind, buf);
}

/* A failed call. ENOENT and ENOTDIR say nothing is there to be found, which a
   reader checks still holds; a call that takes only a directory is recorded
   as "x/", which a regular file at x does not satisfy either. EEXIST is an
   exclusive create meeting a file, which a caller answers with another
   temporary name. EISDIR found a directory. Any other failure -- a refused
   permission, a loop, a name too long -- is an outcome a reader cannot check,
   and a fallback the tool chose after it could be served once the preferred
   path works, so the trace says it saw one. */
static void emit_failure(const char *path, int saved_errno, int wants_directory) {
  if (!extended_records) {
    if (saved_errno == ENOENT) emit('M', path);
    return;
  }
  switch (saved_errno) {
    case ENOENT:
    case ENOTDIR:
      if (wants_directory) emit_directory_probe('M', path); else emit('M', path);
      return;
    case EEXIST:
      return;
    case EISDIR:
      emit('D', path);
      return;
    default:
      emit('U', path);
      return;
  }
}

/* What a successful call did with the path, and what it found there. A read
   is an input; a write says the process made what may be read later; a
   creation says the file did not exist before this call, so a reader may
   excuse its absence afterwards: a toolchain's intermediate, gone by the time
   the trace is read. A write alone does not: opening an existing file
   read-write reads what was there. A read of a file changed since the run
   began is an N, which a reader needs as well before it excuses a path that
   is gone: what was read there before the run made it anew was another file.
   A directory is no input, and a reader tells it from a file read that a
   directory replaced. */
#define VCACHE_ACCESS_READ 1
#define VCACHE_ACCESS_WRITE 2
#define VCACHE_ACCESS_CREATED 4
#define VCACHE_ACCESS_DIRECTORY 8
#define VCACHE_ACCESS_WANTS_DIRECTORY 16
#define VCACHE_ACCESS_UNSUPPORTED 32
#define VCACHE_ACCESS_FRESH 64
#define VCACHE_ACCESS_UNRESOLVABLE 128

#ifdef O_TMPFILE
#define VCACHE_IS_TMPFILE(flags) (((flags) & O_TMPFILE) == O_TMPFILE)
#else
#define VCACHE_IS_TMPFILE(flags) 0
#endif
#ifdef O_PATH
#define VCACHE_IS_PATH_ONLY(flags) (((flags) & O_PATH) == O_PATH)
#else
#define VCACHE_IS_PATH_ONLY(flags) 0
#endif

/* Whether open's variadic mode argument is there to be forwarded. */
static int takes_mode(int flags) {
  return (flags & O_CREAT) != 0 || VCACHE_IS_TMPFILE(flags);
}

/* O_PATH ignores every flag but O_CLOEXEC, O_DIRECTORY and O_NOFOLLOW: such an
   open neither creates nor writes; it finds the path. */
static int open_access(int flags) {
  /* O_TMPFILE names the directory the unnamed file is made in. */
  if (VCACHE_IS_TMPFILE(flags)) return VCACHE_ACCESS_DIRECTORY | VCACHE_ACCESS_WANTS_DIRECTORY;
  const int wants_directory = (flags & O_DIRECTORY) ? VCACHE_ACCESS_WANTS_DIRECTORY : 0;
  if (VCACHE_IS_PATH_ONLY(flags)) return VCACHE_ACCESS_READ | wants_directory;
  const int mode = flags & O_ACCMODE;
  int how = mode == O_WRONLY ? 0 : VCACHE_ACCESS_READ;
  if (mode != O_RDONLY || (flags & (O_CREAT | O_TRUNC)) != 0) how |= VCACHE_ACCESS_WRITE;
  return how | wants_directory;
}

/* O_CREAT and O_EXCL, which fail unless this call makes the file. */
static int creation_proven(int flags) {
  return (flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL) && !VCACHE_IS_TMPFILE(flags) &&
         !VCACHE_IS_PATH_ONLY(flags);
}

/* O_CREAT without O_EXCL makes the file only if nothing is there. The hook
   then tries the call with O_EXCL first, which succeeds exactly when the plain
   call would have made the file, and makes the plain call when it fails. A
   file another process makes between the two is opened as an existing one,
   which is no creation. Only for a reader of the new kinds. */
static int creation_unproven(int flags) {
  return extended_records && (flags & (O_CREAT | O_EXCL)) == O_CREAT &&
         !VCACHE_IS_TMPFILE(flags) && !VCACHE_IS_PATH_ONLY(flags);
}

/* 1 when what `path` names relative to `dirfd` is a directory, following a
   final symlink unless `nofollow`; 0 when it is not or the kernel cannot say.
   `changed` gets its ctime, 0 when there is none. */
static int is_directory_at(int dirfd, const char *path, int nofollow, long long *changed) {
  *changed = 0;
#ifdef SYS_newfstatat
  path = maybe_null(path);
  if (path == NULL) return 0;
  const int saved = errno;
  struct stat st;
  const long r = syscall(SYS_newfstatat, dirfd, path, &st, nofollow ? AT_SYMLINK_NOFOLLOW : 0);
  errno = saved;
  if (r != 0) return 0;
  *changed = ctime_ns(&st);
  return S_ISDIR(st.st_mode);
#else
  (void)dirfd;
  (void)path;
  (void)nofollow;
  return 0;
#endif
}

/* `how` for a successful open of `fd` with `flags`. */
static int opened_how(int fd, int flags, int created) {
  int how = open_access(flags);
  if (created) how |= VCACHE_ACCESS_CREATED | VCACHE_ACCESS_FRESH;
  if (fd < 0) return how;
  const int saved = errno;
  struct stat st;
  const long r = syscall(SYS_fstat, fd, &st);
  errno = saved;
  if (r != 0) return how;
  if (S_ISDIR(st.st_mode)) how |= VCACHE_ACCESS_DIRECTORY;
  if (changed_in_run(ctime_ns(&st))) how |= VCACHE_ACCESS_FRESH;
  return how;
}

/* `how` for a successful stat that returned `mode` and `changed_ns`. A symlink
   that an lstat found is classified by what it names, which is what a reader
   hashes. */
static int stat_how(int dirfd, const char *path, mode_t mode, long long changed_ns,
                    int nofollow) {
  if (nofollow && S_ISLNK(mode)) {
    long long target_changed;
    if (is_directory_at(dirfd, path, 0, &target_changed)) {
      return VCACHE_ACCESS_READ | VCACHE_ACCESS_DIRECTORY;
    }
    if (target_changed > changed_ns) changed_ns = target_changed;
  }
  if (S_ISDIR(mode)) return VCACHE_ACCESS_READ | VCACHE_ACCESS_DIRECTORY;
  return VCACHE_ACCESS_READ | (changed_in_run(changed_ns) ? VCACHE_ACCESS_FRESH : 0);
}

/* stat_how for a struct stat or stat64 the call filled. */
#define STAT_HOW(dirfd, path, st, nofollow)                                           \
  stat_how(dirfd, path, (st)->st_mode,                                                \
           (long long)(st)->st_ctim.tv_sec * 1000000000LL + (st)->st_ctim.tv_nsec, \
           nofollow)

/* `how` for a successful call that says only that `path` is there. */
static int found_how(int dirfd, const char *path) {
  long long changed;
  if (is_directory_at(dirfd, path, 0, &changed)) {
    return VCACHE_ACCESS_READ | VCACHE_ACCESS_DIRECTORY;
  }
  return VCACHE_ACCESS_READ | (changed_in_run(changed) ? VCACHE_ACCESS_FRESH : 0);
}

static int fopen_access(const char *mode) {
  mode = maybe_null(mode);
  if (mode == NULL) return VCACHE_ACCESS_READ;
  const int plus = strchr(mode, '+') != NULL;
  int how = 0;
  if (mode[0] == 'r' || plus) how |= VCACHE_ACCESS_READ;
  if (mode[0] == 'w' || mode[0] == 'a' || plus) how |= VCACHE_ACCESS_WRITE;
  return how;
}

/* Only glibc's "x" proves a creation: "w" and "a" also open an existing file. */
static int fopen_creates_new(const char *mode) {
  mode = maybe_null(mode);
  if (mode == NULL || (mode[0] != 'w' && mode[0] != 'a')) return 0;
  return strchr(mode, 'x') != NULL;
}

static int fopened_how(FILE *file, const char *mode, int created) {
  const int how = fopen_access(mode);
  if (file == NULL) return how | (created ? VCACHE_ACCESS_CREATED : 0);
  /* The descriptor's metadata, with the access the mode string asked for. */
  return how | (opened_how(fileno(file), O_RDONLY, created) &
                (VCACHE_ACCESS_DIRECTORY | VCACHE_ACCESS_FRESH | VCACHE_ACCESS_CREATED));
}

static void emit_open_result(const char *path, int failed, int saved_errno, int how) {
  if (!extended_records) {
    if (failed) {
      if (saved_errno == ENOENT) emit('M', path);
      return;
    }
    if (how & VCACHE_ACCESS_WRITE) emit('W', path);
    if (how & (VCACHE_ACCESS_READ | VCACHE_ACCESS_DIRECTORY)) emit('R', path);
    return;
  }
  if (how & VCACHE_ACCESS_UNRESOLVABLE) {
    emit('Q', path);
    return;
  }
  if (how & VCACHE_ACCESS_UNSUPPORTED) {
    emit('U', path);
    return;
  }
  if (failed) {
    emit_failure(path, saved_errno, how & VCACHE_ACCESS_WANTS_DIRECTORY);
    return;
  }
  if (how & VCACHE_ACCESS_DIRECTORY) {
    emit('D', path);
    return;
  }
  if (how & VCACHE_ACCESS_CREATED) emit('C', path);
  if (how & VCACHE_ACCESS_WRITE) emit('W', path);
  if (how & VCACHE_ACCESS_READ) emit((how & VCACHE_ACCESS_FRESH) ? 'N' : 'R', path);
}

/* The directory `dirfd` names, written to `out` with a trailing '/', and its
   length; 0 when it cannot be named as a path: a descriptor that is not a
   directory in this namespace (a socket, an anonymous inode), or a directory
   since removed, which the kernel spells "<path> (deleted)" and which no
   reader could find again. */
static size_t dirfd_prefix(int dirfd, char *out, size_t size) {
  char proc_path[64];
  int pn = snprintf(proc_path, sizeof proc_path, "/proc/self/fd/%d", dirfd);
  if (pn <= 0 || (size_t)pn >= sizeof proc_path) return 0;
  long n = syscall(SYS_readlinkat, AT_FDCWD, proc_path, out, size - 1);
  if (n <= 0 || (size_t)n >= size - 1 || out[0] != '/') return 0;
  static const char removed[] = " (deleted)";
  size_t used = (size_t)n;
  if (used >= sizeof removed - 1 &&
      memcmp(out + used - (sizeof removed - 1), removed, sizeof removed - 1) == 0) {
    return 0;
  }
  if (out[used - 1] != '/') out[used++] = '/';
  return used;
}

/* `path` appended to the `used` bytes already in `out`; 0 when it does not fit. */
static int append_path(char *out, size_t used, size_t size, const char *path) {
  size_t rest = strlen(path);
  if (used + rest >= size) return 0;
  memcpy(out + used, path, rest + 1);
  return 1;
}

/* The record path of a *at call. A relative path names a file in the
   directory `dirfd` named when the call was made, so that directory is read
   before the call: afterwards another thread may have closed and reused the
   descriptor, or renamed the directory. Treating the path as cwd-relative
   instead records a different file and can omit the real input. */
struct at_path {
  char buf[VCACHE_RECORD_MAX];
  size_t dir_used;
  int dir_known;
};

static void at_path_begin(struct at_path *at, int dirfd, const char *path) {
  path = maybe_null(path);
  int saved = errno;
  at->dir_used = 0;
  at->dir_known = path != NULL && *path != '\0';
  if (at->dir_known && *path != '/' && dirfd != AT_FDCWD) {
    at->dir_used = dirfd_prefix(dirfd, at->buf, sizeof at->buf);
    at->dir_known = at->dir_used > 0;
  }
  errno = saved;
}

static void emit_at_result(struct at_path *at, const char *path, int failed,
                           int saved_errno, int how) {
  path = maybe_null(path);
  /* An empty path names no file: without AT_EMPTY_PATH it is ENOENT by
     definition, with it the descriptor's file was recorded at its open. */
  if (path == NULL || *path == '\0') return;
  if (failed && saved_errno == EEXIST &&
      !(how & (VCACHE_ACCESS_UNSUPPORTED | VCACHE_ACCESS_UNRESOLVABLE))) return;
  if (failed && !extended_records && saved_errno != ENOENT) return;
  if (!at->dir_known || !append_path(at->buf, at->dir_used, sizeof at->buf, path)) {
    mark_incomplete();
    return;
  }
  emit_open_result(at->buf, failed, saved_errno, how);
}

/* A stat of the descriptor itself, as Rust's File::metadata makes with
   statx(fd, "", AT_EMPTY_PATH). The trace follows names, not descriptors: the
   file was recorded when the descriptor was opened, as it is for a read(). */
static int stats_descriptor(const char *path, int flags) {
  path = maybe_null(path);
  return (path == NULL || *path == '\0') && (flags & AT_EMPTY_PATH) != 0;
}

/* The next definition of `sym`, looked up once. Each expansion owns its own
   pointer, so a hook expands this once into a local; the pointer is published
   atomically, as two threads may look it up at once. A symbol the next objects
   lack is remembered as missing too: a later call, from a signal handler or a
   fork child, must not enter the dynamic loader again. */
#define VCACHE_NEXT_MISSING ((void *)(uintptr_t)1)
#define NEXT(sym)                                                          \
  ({                                                                       \
    static void *next_##sym;                                               \
    void *found_##sym = __atomic_load_n(&next_##sym, __ATOMIC_ACQUIRE);    \
    if (found_##sym == NULL) {                                             \
      found_##sym = dlsym(RTLD_NEXT, #sym);                                \
      if (found_##sym == NULL) found_##sym = VCACHE_NEXT_MISSING;          \
      __atomic_store_n(&next_##sym, found_##sym, __ATOMIC_RELEASE);        \
    }                                                                      \
    (__typeof__(&sym))(found_##sym == VCACHE_NEXT_MISSING ? NULL : found_##sym); \
  })

typedef pid_t (*fork_function)(void);

static fork_function resolve_fork(void) {
  return NEXT(fork);
}

pid_t fork(void) {
  const int entry_errno = errno;
  fork_function real_fork = resolve_fork();
  if (real_fork == NULL) { errno = ENOSYS; return -1; }
  const sig_atomic_t previous = trace_thread.fork_pending;
  trace_thread.fork_pending = 1;
  errno = entry_errno;
  const pid_t child = real_fork();
  const int saved = errno;
  /* Reset ownership even when registered handlers were not run. */
  if (child == 0) trace_after_fork_in_child();
  trace_thread.fork_pending = previous;
  errno = saved;
  return child;
}

/* Our own load address, so we can leave ourselves out of the input set.
   Compared by base rather than by name: dladdr and dl_iterate_phdr can spell
   the same object differently, and a name comparison would quietly stop
   matching. */
static ElfW(Addr) self_base(void) {
  static ElfW(Addr) base;
  static int resolved;
  if (!resolved) {
    resolved = 1;
    Dl_info info;
    if (dladdr((void *)(uintptr_t)&self_base, &info) != 0) {
      base = (ElfW(Addr))(uintptr_t)info.dli_fbase;
    }
  }
  return base;
}

/* The kernel's vDSO, which ld.so lists under a bare name but is no file. */
static int is_vdso(const struct dl_phdr_info *info) {
  uintptr_t ehdr = (uintptr_t)getauxval(AT_SYSINFO_EHDR);
  if (ehdr == 0) return 0;
  return (uintptr_t)info->dlpi_phdr == ehdr + ((const ElfW(Ehdr) *)ehdr)->e_phoff;
}

/* What `path` is, without changing errno: 0 when stat finds it (filling `st`),
   else the error. */
static int stat_error(const char *path, struct stat *st) {
#ifdef SYS_newfstatat
  const int saved = errno;
  const long r = syscall(SYS_newfstatat, AT_FDCWD, path, st, 0);
  const int error = r == 0 ? 0 : errno;
  errno = saved;
  return error;
#else
  (void)path;
  (void)st;
  return ENOSYS;
#endif
}

/* `dir` "/" `name` in `out`; 0 when it does not fit. */
static int join_path(char *out, size_t size, const char *dir, size_t dir_length,
                     const char *name) {
  const size_t name_length = strlen(name);
  if (dir_length + 1 + name_length >= size) return 0;
  memcpy(out, dir, dir_length);
  out[dir_length] = '/';
  memcpy(out + dir_length + 1, name, name_length + 1);
  return 1;
}

/* A search candidate: S when nothing is there, which is an input of a link
   (something appearing there is found first); L when another file is there,
   whose bytes the search may have passed over for a reason that can change; D
   for a directory; U when the kernel cannot say. A file that is the one found
   (`found`, same device and inode) needs no record. */
static void emit_search_candidate(const char *candidate, const struct stat *found) {
  struct stat st;
  const int error = stat_error(candidate, &st);
  if (error == ENOENT || error == ENOTDIR) {
    emit('S', candidate);
  } else if (error != 0) {
    emit('U', candidate);
  } else if (S_ISDIR(st.st_mode)) {
    emit('D', candidate);
  } else if (found == NULL || st.st_dev != found->st_dev || st.st_ino != found->st_ino) {
    emit('L', candidate);
  }
}

/* The directories the dynamic loader searches for a DT_NEEDED name or a
   dlopen without a slash, gathered over every loaded object (each one's
   DT_RPATH and DT_RUNPATH, LD_LIBRARY_PATH as the loader read it at startup,
   and the system directories), as glibc reports them (RTLD_DI_SERINFO, with
   $ORIGIN expanded). Rebuilt by each scan, which holds the scan lock. */
#define VCACHE_SEARCH_DIRS_MAX 256
#define VCACHE_SEARCH_BYTES 65536
static char search_dir_bytes[VCACHE_SEARCH_BYTES];
static size_t search_dir_begin[VCACHE_SEARCH_DIRS_MAX];
static size_t search_dir_length[VCACHE_SEARCH_DIRS_MAX];
/* 0 unknown, 1 absent (recorded), 2 there. */
static unsigned char search_dir_state[VCACHE_SEARCH_DIRS_MAX];
static size_t search_dir_count;
static size_t search_dir_used;

static void add_search_dir(const char *dir) {
  size_t n = strlen(dir);
  while (n > 1 && dir[n - 1] == '/') --n;
  if (n == 0) return;
  for (size_t i = 0; i < search_dir_count; ++i) {
    if (search_dir_length[i] == n && memcmp(search_dir_bytes + search_dir_begin[i], dir, n) == 0) {
      return;
    }
  }
  if (search_dir_count == VCACHE_SEARCH_DIRS_MAX || search_dir_used + n + 1 > VCACHE_SEARCH_BYTES) {
    mark_incomplete();
    return;
  }
  memcpy(search_dir_bytes + search_dir_used, dir, n);
  search_dir_bytes[search_dir_used + n] = '\0';
  search_dir_begin[search_dir_count] = search_dir_used;
  search_dir_length[search_dir_count] = n;
  search_dir_state[search_dir_count] = 0;
  ++search_dir_count;
  search_dir_used += n + 1;
}

static void gather_search_dirs(void) {
  search_dir_count = 0;
  search_dir_used = 0;
  for (struct link_map *map = _r_debug.r_map; map != NULL; map = map->l_next) {
    Dl_serinfo sizes;
    if (dlinfo(map, RTLD_DI_SERINFOSIZE, &sizes) != 0) {
      mark_incomplete();
      continue;
    }
    union {
      Dl_serinfo info;
      char bytes[8192];
    } paths;
    if (sizes.dls_size > sizeof paths) {
      mark_incomplete();
      continue;
    }
    paths.info.dls_size = sizes.dls_size;
    paths.info.dls_cnt = sizes.dls_cnt;
    if (dlinfo(map, RTLD_DI_SERINFO, &paths.info) != 0) {
      mark_incomplete();
      continue;
    }
    for (unsigned int i = 0; i < paths.info.dls_cnt; ++i) {
      add_search_dir(paths.info.dls_serpath[i].dls_name);
    }
  }
}

/* Whether search directory `i` exists, recording its absence once. A
   directory with a glibc-hwcaps tree is searched there first, in an order set
   by the CPU, which no record states. */
static int search_dir_there(size_t i) {
  if (search_dir_state[i] == 0) {
    const char *dir = search_dir_bytes + search_dir_begin[i];
    struct stat st;
    const int error = stat_error(dir, &st);
    search_dir_state[i] = error == ENOENT || error == ENOTDIR ? 1 : 2;
    if (search_dir_state[i] == 1) emit('S', dir);
    if (search_dir_state[i] == 2 && strstr(dir, "/glibc-hwcaps/") == NULL) {
      char hwcaps[VCACHE_RECORD_MAX];
      if (join_path(hwcaps, sizeof hwcaps, dir, search_dir_length[i], "glibc-hwcaps")) {
        const int hwcaps_error = stat_error(hwcaps, &st);
        emit(hwcaps_error == ENOENT || hwcaps_error == ENOTDIR ? 'S' : 'U', hwcaps);
      } else {
        mark_incomplete();
      }
    }
  }
  return search_dir_state[i] == 2;
}

/* For a shared object found at `loaded`, its name in every other directory
   the loader searches: a file installed in an earlier one is found instead. */
static void emit_loader_search(const char *loaded) {
  const char *slash = strrchr(loaded, '/');
  if (slash == NULL || slash[1] == '\0') return;
  const char *name = slash + 1;
  const size_t loaded_dir_length = (size_t)(slash - loaded);
  struct stat found;
  const int found_known = stat_error(loaded, &found) == 0;
  for (size_t i = 0; i < search_dir_count; ++i) {
    const char *dir = search_dir_bytes + search_dir_begin[i];
    if (search_dir_length[i] == loaded_dir_length && memcmp(dir, loaded, loaded_dir_length) == 0) {
      continue;
    }
    if (!search_dir_there(i)) continue;
    char candidate[VCACHE_RECORD_MAX];
    if (!join_path(candidate, sizeof candidate, dir, search_dir_length[i], name)) {
      mark_incomplete();
      continue;
    }
    emit_search_candidate(candidate, found_known ? &found : NULL);
  }
}

static int announce_object(struct dl_phdr_info *info, size_t size, void *data) {
  (void)size;
  (void)data;
  /* The main program, announced as P. */
  if (info->dlpi_name == NULL || info->dlpi_name[0] == '\0') return 0;

  /* The tracer observes the link; it does not take part in it. Recording
     ourselves would make every rebuild of vcache invalidate every link entry,
     for a file that cannot affect the output. */
  if (info->dlpi_addr == self_base()) return 0;
  if (is_vdso(info)) return 0;

  /* Dependencies are loaded before interposition is active. Include every
     other already-loaded DSO: for the common linkers the implementation is a
     shared library -- ld.bfd's logic lives in libbfd, lld's in libLLVM -- and
     libz/libzstd emit output bytes directly for compressed debug sections.
     Its own kind, so a reader that keys the toolchain another way can tell
     these apart from the files the process opened. */
  char resolved[VCACHE_RECORD_MAX];
  const char *loaded = info->dlpi_name;
  if (loaded[0] != '/') {
    /* Found through a relative LD_LIBRARY_PATH or DT_RUNPATH entry, the name
       is the one ld.so opened, relative to the directory the process started
       in. */
    size_t used = cwd_prefix(resolved, sizeof resolved);
    if (used == 0 || !append_path(resolved, used, sizeof resolved, info->dlpi_name)) {
      mark_incomplete();
      return 0;
    }
    loaded = resolved;
  }
  emit('L', loaded);
  if (extended_records) emit_loader_search(loaded);
  return 0;
}

/* The loader's count of objects it has added, which grows with each dlopen. */
static int read_loader_adds(struct dl_phdr_info *info, size_t size, void *data) {
  if (size >= offsetof(struct dl_phdr_info, dlpi_adds) + sizeof info->dlpi_adds) {
    *(unsigned long long *)data = info->dlpi_adds;
  }
  return 1;
}

static unsigned long long loader_adds(void) {
  unsigned long long adds = 0;
  dl_iterate_phdr(read_loader_adds, &adds);
  return adds;
}

/* Set once the constructor has announced what the loader loaded before main. */
static int loader_announced;
static unsigned long long loader_adds_announced;
static int loader_scan_lock;

/* Announces every loaded object, with the loader's search for it. */
static void announce_loaded_objects(unsigned long long adds) {
  int unlocked = 0;
  if (!__atomic_compare_exchange_n(&loader_scan_lock, &unlocked, 1, 0, __ATOMIC_ACQUIRE,
                                   __ATOMIC_RELAXED)) {
    return;  /* another thread is announcing; a later record sees the count again */
  }
  trace_thread.announcing = 1;
  __atomic_store_n(&loader_adds_announced, adds, __ATOMIC_RELEASE);
  if (extended_records) gather_search_dirs();
  dl_iterate_phdr(announce_object, NULL);
  trace_thread.announcing = 0;
  __atomic_store_n(&loader_scan_lock, 0, __ATOMIC_RELEASE);
}

/* A plugin dlopen loads after the constructor ran: announced at the next
   record, at its dlclose, or at exit, whichever comes first. */
static void announce_new_objects(void) {
  if (!__atomic_load_n(&loader_announced, __ATOMIC_ACQUIRE) || trace_thread.announcing) return;
  const unsigned long long adds = loader_adds();
  if (adds != __atomic_load_n(&loader_adds_announced, __ATOMIC_ACQUIRE)) {
    announce_loaded_objects(adds);
  }
}

int dlclose(void *handle) {
  __typeof__(&dlclose) real = NEXT(dlclose);
  if (real == NULL) return -1;
  announce_new_objects();
  return real(handle);
}

__attribute__((destructor)) static void announce_objects_at_exit(void) {
  announce_new_objects();
}

/* The first word of /proc/self/cmdline, the name the process was run under. */
static int read_program_name(char *out, size_t size) {
  const int fd = (int)syscall(SYS_openat, AT_FDCWD, "/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0;
  long n;
  do { n = syscall(SYS_read, fd, out, size - 1); } while (n < 0 && errno == EINTR);
  syscall(SYS_close, fd);
  if (n <= 0) return 0;
  out[n] = '\0';
  return out[0] != '\0' && strlen(out) < (size_t)n;
}

/* A program run under a name without a slash was found along PATH, as
   execvp searches it: every earlier candidate was absent (S) or could not run
   (U), and the one that ran is read through that spelling (L), which a
   symlink retargeted would change. A name not found along PATH was run some
   other way, and these records are only extra. */
static void emit_exec_search(void) {
  char name[VCACHE_RECORD_MAX];
  if (!read_program_name(name, sizeof name) || strchr(name, '/') != NULL) return;
  const char *search = getenv("PATH");
  if (search == NULL) search = "/bin:/usr/bin";
  for (const char *entry = search;; ++entry) {
    const char *end = strchr(entry, ':');
    const size_t length = end != NULL ? (size_t)(end - entry) : strlen(entry);
    char candidate[VCACHE_RECORD_MAX];
    if (!join_path(candidate, sizeof candidate, length > 0 ? entry : ".", length > 0 ? length : 1,
                   name)) {
      mark_incomplete();
      return;
    }
    struct stat st;
    const int error = stat_error(candidate, &st);
    if (error == ENOENT || error == ENOTDIR) {
      emit('S', candidate);
    } else if (error == 0 && S_ISREG(st.st_mode) &&
               syscall(SYS_faccessat, AT_FDCWD, candidate, X_OK) == 0) {
      emit('L', candidate);
      return;
    } else {
      emit('U', candidate);
    }
    if (end == NULL) return;
    entry = end;
  }
}

/* The mkstemp family is looked up here, before the program runs: glibc
   documents mkstemp as async-signal-safe, and a first call from a signal
   handler or a fork child must not enter the dynamic loader. */
static void resolve_temporary_file_hooks(void);

__attribute__((constructor)) static void announce_self(void) {
  const char *records = getenv("VCACHE_TRACE_RECORDS");
  extended_records = records != NULL && strcmp(records, "2") == 0;
  const char *start = getenv("VCACHE_TRACE_START");
  if (start != NULL) {
    long long value = 0;
    for (; *start >= '0' && *start <= '9' && value <= (LLONG_MAX - 9) / 10; ++start) {
      value = value * 10 + (*start - '0');
    }
    if (*start == '\0') trace_start_ns = value;
  }
  (void)resolve_fork();
  (void)NEXT(dlclose);
  resolve_temporary_file_hooks();
  pthread_atfork(fsize_before_fork, NULL, after_fork_in_child);
  const unsigned long long adds = loader_adds();
  char exe[4096];
  long n = syscall(SYS_readlinkat, AT_FDCWD, "/proc/self/exe", exe, sizeof exe - 1);
  if (n > 0) {
    exe[n] = '\0';
    /* The handshake: this process writes the records its reader asked for. A
       P with no H came from a process that does not. */
    if (extended_records) emit('H', exe);
    emit('P', exe);
  }
  if (extended_records) {
    emit_exec_search();
    /* Where the loader looks a name up before the system directories. */
    emit_search_candidate("/etc/ld.so.cache", NULL);
  }
  announce_loaded_objects(adds);
  __atomic_store_n(&loader_announced, 1, __ATOMIC_RELEASE);
}
/* The mode is forwarded whenever the call has one: O_TMPFILE takes one as
   O_CREAT does, and a missing one would make the unnamed file 0000. */
#define VCACHE_OPEN_HOOK(name)                                             \
  int name(const char *path, int flags, ...) {                             \
    mode_t m = 0;                                                          \
    if (takes_mode(flags)) {                                               \
      va_list a;                                                           \
      va_start(a, flags);                                                  \
      m = (mode_t)va_arg(a, int);                                          \
      va_end(a);                                                           \
    }                                                                      \
    __typeof__(&name) real = NEXT(name);                                   \
    int created = 0, r;                                                    \
    if (creation_unproven(flags) && (r = real(path, flags | O_EXCL, m)) >= 0) { \
      created = 1;                                                         \
    } else {                                                               \
      r = real(path, flags, m);                                            \
      created = r >= 0 && creation_proven(flags);                          \
    }                                                                      \
    int saved = errno;                                                     \
    emit_open_result(path, r < 0, saved, opened_how(r, flags, created));   \
    errno = saved;                                                         \
    return r;                                                              \
  }

#define VCACHE_OPENAT_HOOK(name)                                           \
  int name(int dirfd, const char *path, int flags, ...) {                  \
    mode_t m = 0;                                                          \
    if (takes_mode(flags)) {                                               \
      va_list a;                                                           \
      va_start(a, flags);                                                  \
      m = (mode_t)va_arg(a, int);                                          \
      va_end(a);                                                           \
    }                                                                      \
    struct at_path at;                                                     \
    at_path_begin(&at, dirfd, path);                                       \
    __typeof__(&name) real = NEXT(name);                                   \
    int created = 0, r;                                                    \
    if (creation_unproven(flags) && (r = real(dirfd, path, flags | O_EXCL, m)) >= 0) { \
      created = 1;                                                         \
    } else {                                                               \
      r = real(dirfd, path, flags, m);                                     \
      created = r >= 0 && creation_proven(flags);                          \
    }                                                                      \
    int saved = errno;                                                     \
    emit_at_result(&at, path, r < 0, saved, opened_how(r, flags, created)); \
    errno = saved;                                                         \
    return r;                                                              \
  }

VCACHE_OPEN_HOOK(open)
VCACHE_OPEN_HOOK(open64)
VCACHE_OPENAT_HOOK(openat)
VCACHE_OPENAT_HOOK(openat64)

/* What open and openat become under _FORTIFY_SOURCE with a mode-less call,
   which cannot create a file. */
int __open_2(const char *path, int flags);
int __open64_2(const char *path, int flags);
int __openat_2(int dirfd, const char *path, int flags);
int __openat64_2(int dirfd, const char *path, int flags);

int __open_2(const char *path, int flags) {
  int r = NEXT(__open_2)(path, flags);
  int saved = errno;
  emit_open_result(path, r < 0, saved, opened_how(r, flags, 0));
  errno = saved;
  return r;
}

int __open64_2(const char *path, int flags) {
  int r = NEXT(__open64_2)(path, flags);
  int saved = errno;
  emit_open_result(path, r < 0, saved, opened_how(r, flags, 0));
  errno = saved;
  return r;
}

int __openat_2(int dirfd, const char *path, int flags) {
  struct at_path at;
  at_path_begin(&at, dirfd, path);
  int r = NEXT(__openat_2)(dirfd, path, flags);
  int saved = errno;
  emit_at_result(&at, path, r < 0, saved, opened_how(r, flags, 0));
  errno = saved;
  return r;
}

int __openat64_2(int dirfd, const char *path, int flags) {
  struct at_path at;
  at_path_begin(&at, dirfd, path);
  int r = NEXT(__openat64_2)(dirfd, path, flags);
  int saved = errno;
  emit_at_result(&at, path, r < 0, saved, opened_how(r, flags, 0));
  errno = saved;
  return r;
}

FILE *fopen(const char *path, const char *mode) {
  FILE *r = NEXT(fopen)(path, mode);
  int saved = errno;
  emit_open_result(path, r == NULL, saved,
                   fopened_how(r, mode, r != NULL && fopen_creates_new(mode)));
  errno = saved;
  return r;
}

FILE *fopen64(const char *path, const char *mode) {
  FILE *r = NEXT(fopen64)(path, mode);
  int saved = errno;
  emit_open_result(path, r == NULL, saved,
                   fopened_how(r, mode, r != NULL && fopen_creates_new(mode)));
  errno = saved;
  return r;
}

/* Kernel constants, for headers older than renameat2 (CentOS 7's). */
#define VCACHE_RENAME_NOREPLACE 1U
#define VCACHE_RENAME_EXCHANGE 2U
#define VCACHE_RENAME_WHITEOUT 4U
#if !defined(SYS_renameat2) && defined(__x86_64__)
#define SYS_renameat2 316
#elif !defined(SYS_renameat2) && defined(__aarch64__)
#define SYS_renameat2 276
#endif

/* A rename moves the source's bytes to a new name: the source is read, and the
   destination written. mold moves an existing output aside, reopens it under
   the temporary name to write over it, and moves it back; without records the
   temporary would look like an input that went missing. The destination is
   created only when nothing was there, which only RENAME_NOREPLACE proves, so
   a plain rename is first tried as one (rename_trial). What no record states
   is a U: a directory moved, with whatever was read below it; an exchange,
   which leaves each name the other's bytes; a whiteout; and a failure other
   than a missing source or destination directory, after which the tool goes
   on some other way. Only for a reader that asked for the new kinds. */
struct rename_trial {
  int was_directory;
  /* The source's ctime before the call; 0 when unknown. */
  long long source_changed_ns;
  int created;
  /* The plain call is still to be made. */
  int pending;
  long result;
};

static struct rename_trial rename_try_noreplace(int from_dirfd, const char *from,
                                                int to_dirfd, const char *to,
                                                unsigned int flags) {
  struct rename_trial trial = {0, 0, 0, 1, -1};
  if (!extended_records) return trial;
  trial.was_directory = is_directory_at(from_dirfd, from, 1, &trial.source_changed_ns);
#ifdef SYS_renameat2
  if (trial.was_directory || flags != 0) return trial;
  const int saved = errno;
  trial.result = syscall(SYS_renameat2, from_dirfd, from, to_dirfd, to, VCACHE_RENAME_NOREPLACE);
  if (trial.result == 0) {
    trial.created = 1;
    trial.pending = 0;
  }
  errno = saved;
#else
  (void)to_dirfd;
  (void)to;
  (void)flags;
#endif
  return trial;
}

/* Whether lstat finds nothing at `path`: ENOENT or ENOTDIR. */
static int nothing_at(const char *path) {
#ifdef SYS_newfstatat
  const int saved = errno;
  struct stat st;
  const long r = syscall(SYS_newfstatat, AT_FDCWD, path, &st, AT_SYMLINK_NOFOLLOW);
  const int absent = r != 0 && (errno == ENOENT || errno == ENOTDIR);
  errno = saved;
  return absent;
#else
  (void)path;
  return 0;
#endif
}

/* The directory `path` is in, as a probe for a directory: "x/" for "x/name". */
static void emit_parent_probe(char kind, const char *path) {
  const char *slash = strrchr(path, '/');
  if (slash == NULL || slash == path) return;
  char parent[VCACHE_RECORD_MAX];
  const size_t n = (size_t)(slash - path) + 1;
  if (n >= sizeof parent) {
    mark_incomplete();
    return;
  }
  memcpy(parent, path, n);
  parent[n] = '\0';
  emit(kind, parent);
}

static void emit_renamed(const char *from, const char *to, int failed, int saved_errno,
                         const struct rename_trial *trial, unsigned int flags) {
  if (!extended_records) return;
  if (trial->was_directory ||
      (flags & (VCACHE_RENAME_EXCHANGE | VCACHE_RENAME_WHITEOUT)) != 0) {
    emit('U', from);
    emit('U', to);
    return;
  }
  if (failed) {
    if ((saved_errno == ENOENT || saved_errno == ENOTDIR) && nothing_at(from)) {
      /* Nothing at the source: the rename failed for that, and finds it once
         something is there. */
      emit('M', from);
    } else if (saved_errno == ENOENT) {
      /* The source is there, so the destination's directory is not. */
      emit_parent_probe('M', to);
    } else {
      emit('U', from);
      emit('U', to);
    }
    return;
  }
  const int created = trial->created || (flags & VCACHE_RENAME_NOREPLACE) != 0;
  emit_open_result(from, 0, 0,
                   VCACHE_ACCESS_READ |
                       (changed_in_run(trial->source_changed_ns) ? VCACHE_ACCESS_FRESH : 0));
  emit_open_result(to, 0, 0, VCACHE_ACCESS_WRITE | (created ? VCACHE_ACCESS_CREATED : 0));
}

/* The record paths of both names of a rename, each resolved against its
   directory before the call. False, with the loss marked, when a side's
   directory cannot be named. */
static int rename_record_paths(struct at_path *from_at, const char *from, struct at_path *to_at,
                               const char *to) {
  from = maybe_null(from);
  to = maybe_null(to);
  if (from == NULL || *from == '\0' || to == NULL || *to == '\0') return 0;
  if (!from_at->dir_known || !to_at->dir_known ||
      !append_path(from_at->buf, from_at->dir_used, sizeof from_at->buf, from) ||
      !append_path(to_at->buf, to_at->dir_used, sizeof to_at->buf, to)) {
    mark_incomplete();
    return 0;
  }
  return 1;
}

int rename(const char *from, const char *to) {
  struct at_path from_at, to_at;
  at_path_begin(&from_at, AT_FDCWD, from);
  at_path_begin(&to_at, AT_FDCWD, to);
  struct rename_trial trial = rename_try_noreplace(AT_FDCWD, from, AT_FDCWD, to, 0);
  int r = trial.pending ? NEXT(rename)(from, to) : (int)trial.result;
  int saved = errno;
  if (extended_records && rename_record_paths(&from_at, from, &to_at, to)) {
    emit_renamed(from_at.buf, to_at.buf, r != 0, saved, &trial, 0);
  }
  errno = saved;
  return r;
}

int renameat(int from_dirfd, const char *from, int to_dirfd, const char *to) {
  struct at_path from_at, to_at;
  at_path_begin(&from_at, from_dirfd, from);
  at_path_begin(&to_at, to_dirfd, to);
  struct rename_trial trial = rename_try_noreplace(from_dirfd, from, to_dirfd, to, 0);
  int r = trial.pending ? NEXT(renameat)(from_dirfd, from, to_dirfd, to) : (int)trial.result;
  int saved = errno;
  if (extended_records && rename_record_paths(&from_at, from, &to_at, to)) {
    emit_renamed(from_at.buf, to_at.buf, r != 0, saved, &trial, 0);
  }
  errno = saved;
  return r;
}

/* Declared here: glibc's headers have it from 2.28, and a tracer built on an
   older one must still see a program that calls it. */
int renameat2(int from_dirfd, const char *from, int to_dirfd, const char *to, unsigned int flags);
int renameat2(int from_dirfd, const char *from, int to_dirfd, const char *to, unsigned int flags) {
  __typeof__(&renameat2) real = NEXT(renameat2);
  if (real == NULL) {
    errno = ENOSYS;
    return -1;
  }
  struct at_path from_at, to_at;
  at_path_begin(&from_at, from_dirfd, from);
  at_path_begin(&to_at, to_dirfd, to);
  struct rename_trial trial = rename_try_noreplace(from_dirfd, from, to_dirfd, to, flags);
  int r = trial.pending ? real(from_dirfd, from, to_dirfd, to, flags) : (int)trial.result;
  int saved = errno;
  if (extended_records && rename_record_paths(&from_at, from, &to_at, to)) {
    emit_renamed(from_at.buf, to_at.buf, r != 0, saved, &trial, flags);
  }
  errno = saved;
  return r;
}

/* The mkstemp family creates its file with an open inside libc that no hook
   sees, and gcc, collect2 and lto-wrapper make their intermediates with it
   (libiberty's make_temp_file calls mkstemps). The file it names is created
   for reading and writing; without a record of that, an intermediate gone by
   the time the trace is read would look like an input that went missing. A
   libc without one fails the call as unknown. */
#define VCACHE_MKSTEMP_HOOK(name, params, args)                         \
  static __typeof__(&name) resolve_##name(void) { return NEXT(name); }   \
  int name params {                                                     \
    __typeof__(&name) real = resolve_##name();                          \
    if (real == NULL) {                                                 \
      errno = ENOSYS;                                                   \
      return -1;                                                        \
    }                                                                   \
    int r = real args;                                                  \
    int saved = errno;                                                  \
    if (r >= 0) {                                                       \
      emit_open_result(tmpl, 0, 0, VCACHE_ACCESS_READ | VCACHE_ACCESS_WRITE | \
                       VCACHE_ACCESS_CREATED | VCACHE_ACCESS_FRESH);    \
    }                                                                   \
    errno = saved;                                                      \
    return r;                                                           \
  }

int mkstemp64(char *tmpl);
int mkostemp64(char *tmpl, int flags);
int mkstemps64(char *tmpl, int suffixlen);
int mkostemps64(char *tmpl, int suffixlen, int flags);
VCACHE_MKSTEMP_HOOK(mkstemp, (char *tmpl), (tmpl))
VCACHE_MKSTEMP_HOOK(mkstemp64, (char *tmpl), (tmpl))
VCACHE_MKSTEMP_HOOK(mkostemp, (char *tmpl, int flags), (tmpl, flags))
VCACHE_MKSTEMP_HOOK(mkostemp64, (char *tmpl, int flags), (tmpl, flags))
VCACHE_MKSTEMP_HOOK(mkstemps, (char *tmpl, int suffixlen), (tmpl, suffixlen))
VCACHE_MKSTEMP_HOOK(mkstemps64, (char *tmpl, int suffixlen), (tmpl, suffixlen))
VCACHE_MKSTEMP_HOOK(mkostemps, (char *tmpl, int suffixlen, int flags), (tmpl, suffixlen, flags))
VCACHE_MKSTEMP_HOOK(mkostemps64, (char *tmpl, int suffixlen, int flags),
                    (tmpl, suffixlen, flags))

static void resolve_temporary_file_hooks(void) {
  (void)resolve_mkstemp();
  (void)resolve_mkstemp64();
  (void)resolve_mkostemp();
  (void)resolve_mkostemp64();
  (void)resolve_mkstemps();
  (void)resolve_mkstemps64();
  (void)resolve_mkostemps();
  (void)resolve_mkostemps64();
}

/* glibc before 2.33 exports none of stat, lstat, fstatat or their 64-bit
   forms, and before 2.28 no statx: its headers turned the calls into the
   __xstat family. A program that looks a call up by name, as Rust's std does
   statx, still finds the hook, which then has no next definition. These take
   the legacy entry point with the layout version of the headers the tracer
   was built against, which are no newer than the glibc it runs on, or fail as
   a call the kernel does not know. */
int __xstat(int ver, const char *path, struct stat *st);
int __xstat64(int ver, const char *path, struct stat64 *st);
int __lxstat(int ver, const char *path, struct stat *st);
int __lxstat64(int ver, const char *path, struct stat64 *st);
int __fxstatat(int ver, int dirfd, const char *path, struct stat *st, int flags);
int __fxstatat64(int ver, int dirfd, const char *path, struct stat64 *st, int flags);

#ifdef _STAT_VER
#define LEGACY_STAT(sym, ...)                                \
  do {                                                       \
    __typeof__(&sym) legacy = NEXT(sym);                     \
    if (legacy != NULL) return legacy(_STAT_VER, __VA_ARGS__); \
  } while (0)
#else
#define LEGACY_STAT(sym, ...) do {} while (0)
#endif

static int next_stat(const char *path, struct stat *st) {
  __typeof__(&stat) real = NEXT(stat);
  if (real != NULL) return real(path, st);
  LEGACY_STAT(__xstat, path, st);
  errno = ENOSYS;
  return -1;
}

static int next_lstat(const char *path, struct stat *st) {
  __typeof__(&lstat) real = NEXT(lstat);
  if (real != NULL) return real(path, st);
  LEGACY_STAT(__lxstat, path, st);
  errno = ENOSYS;
  return -1;
}

static int next_stat64(const char *path, struct stat64 *st) {
  __typeof__(&stat64) real = NEXT(stat64);
  if (real != NULL) return real(path, st);
  LEGACY_STAT(__xstat64, path, st);
  errno = ENOSYS;
  return -1;
}

static int next_lstat64(const char *path, struct stat64 *st) {
  __typeof__(&lstat64) real = NEXT(lstat64);
  if (real != NULL) return real(path, st);
  LEGACY_STAT(__lxstat64, path, st);
  errno = ENOSYS;
  return -1;
}

static int next_fstatat(int dirfd, const char *path, struct stat *st, int flags) {
  __typeof__(&fstatat) real = NEXT(fstatat);
  if (real != NULL) return real(dirfd, path, st, flags);
  LEGACY_STAT(__fxstatat, dirfd, path, st, flags);
  errno = ENOSYS;
  return -1;
}

static int next_fstatat64(int dirfd, const char *path, struct stat64 *st, int flags) {
  __typeof__(&fstatat64) real = NEXT(fstatat64);
  if (real != NULL) return real(dirfd, path, st, flags);
  LEGACY_STAT(__fxstatat64, dirfd, path, st, flags);
  errno = ENOSYS;
  return -1;
}

int stat(const char *path, struct stat *st) {
  int r = next_stat(path, st);
  int saved = errno;
  emit_open_result(path, r != 0, saved, r == 0 ? STAT_HOW(AT_FDCWD, path, st, 0) : 0);
  errno = saved;
  return r;
}

int lstat(const char *path, struct stat *st) {
  int r = next_lstat(path, st);
  int saved = errno;
  emit_open_result(path, r != 0, saved, r == 0 ? STAT_HOW(AT_FDCWD, path, st, 1) : 0);
  errno = saved;
  return r;
}

int access(const char *path, int mode) {
  int r = NEXT(access)(path, mode);
  int saved = errno;
  emit_open_result(path, r != 0, saved, r == 0 ? found_how(AT_FDCWD, path) : 0);
  errno = saved;
  return r;
}

/* gnulib and coreutils probe with these; eaccess is a separate symbol. */
int euidaccess(const char *path, int mode) {
  int r = NEXT(euidaccess)(path, mode);
  int saved = errno;
  emit_open_result(path, r != 0, saved, r == 0 ? found_how(AT_FDCWD, path) : 0);
  errno = saved;
  return r;
}

int eaccess(const char *path, int mode) {
  int r = NEXT(eaccess)(path, mode);
  int saved = errno;
  emit_open_result(path, r != 0, saved, r == 0 ? found_how(AT_FDCWD, path) : 0);
  errno = saved;
  return r;
}

int faccessat(int dirfd, const char *path, int mode, int flags) {
  struct at_path at;
  at_path_begin(&at, dirfd, path);
  int r = NEXT(faccessat)(dirfd, path, mode, flags);
  int saved = errno;
  emit_at_result(&at, path, r != 0, saved, r == 0 ? found_how(dirfd, path) : 0);
  errno = saved;
  return r;
}

int fstatat(int dirfd, const char *path, struct stat *st, int flags) {
  if (stats_descriptor(path, flags)) return next_fstatat(dirfd, path, st, flags);
  struct at_path at;
  at_path_begin(&at, dirfd, path);
  int r = next_fstatat(dirfd, path, st, flags);
  int saved = errno;
  emit_at_result(&at, path, r != 0, saved,
                 r == 0 ? STAT_HOW(dirfd, path, st, flags & AT_SYMLINK_NOFOLLOW) : 0);
  errno = saved;
  return r;
}

/* A directory listed: what is in it is an input, which no record states. */
DIR *opendir(const char *path) {
  DIR *r = NEXT(opendir)(path);
  int saved = errno;
  if (r != NULL) emit(extended_records ? 'E' : 'D', path); else emit_failure(path, saved, 1);
  errno = saved;
  return r;
}

/* EINVAL: the path is there and is not a symbolic link. */
ssize_t readlink(const char *path, char *buf, size_t n) {
  ssize_t r = NEXT(readlink)(path, buf, n);
  int saved = errno;
  const int found = r >= 0 || (extended_records && saved == EINVAL);
  emit_open_result(path, !found, saved, found ? found_how(AT_FDCWD, path) : 0);
  errno = saved;
  return r;
}

int stat64(const char *path, struct stat64 *st) {
  int r = next_stat64(path, st);
  int saved = errno;
  emit_open_result(path, r != 0, saved, r == 0 ? STAT_HOW(AT_FDCWD, path, st, 0) : 0);
  errno = saved;
  return r;
}

int lstat64(const char *path, struct stat64 *st) {
  int r = next_lstat64(path, st);
  int saved = errno;
  emit_open_result(path, r != 0, saved, r == 0 ? STAT_HOW(AT_FDCWD, path, st, 1) : 0);
  errno = saved;
  return r;
}

int fstatat64(int dirfd, const char *path, struct stat64 *st, int flags) {
  if (stats_descriptor(path, flags)) return next_fstatat64(dirfd, path, st, flags);
  struct at_path at;
  at_path_begin(&at, dirfd, path);
  int r = next_fstatat64(dirfd, path, st, flags);
  int saved = errno;
  emit_at_result(&at, path, r != 0, saved,
                 r == 0 ? STAT_HOW(dirfd, path, st, flags & AT_SYMLINK_NOFOLLOW) : 0);
  errno = saved;
  return r;
}

/* statx is what newer libstdc++ and LLVM reach for. Forward-declared, so the
   hook builds against a glibc whose headers predate it (2.28) too. Under such
   a glibc it fails as an old kernel's statx does, which sends Rust's std back
   to stat64, whose call reaches the __xstat64 hook below. The file type is
   read from the kernel's layout: stx_mask at offset 0, stx_mode at 28. */
struct statx;
int statx(int dirfd, const char *path, int flags, unsigned int mask, struct statx *st) {
  __typeof__(&statx) real = NEXT(statx);
  if (real == NULL) {
    errno = ENOSYS;
    return -1;
  }
  if (stats_descriptor(path, flags)) return real(dirfd, path, flags, mask, st);
  struct at_path at;
  at_path_begin(&at, dirfd, path);
  int r = real(dirfd, path, flags, mask, st);
  int saved = errno;
  int how = 0;
  if (r == 0) {
    uint32_t returned;
    uint16_t mode;
    int64_t changed_seconds = 0;
    uint32_t changed_nanoseconds = 0;
    memcpy(&returned, st, sizeof returned);
    memcpy(&mode, (const char *)st + 28, sizeof mode);
    memcpy(&changed_seconds, (const char *)st + 96, sizeof changed_seconds);
    memcpy(&changed_nanoseconds, (const char *)st + 104, sizeof changed_nanoseconds);
    const uint32_t statx_type = 0x1, statx_ctime = 0x80;
    const long long changed_ns = (returned & statx_ctime) != 0
        ? (long long)changed_seconds * 1000000000LL + changed_nanoseconds : 0;
    how = (returned & statx_type) != 0
              ? stat_how(dirfd, path, mode, changed_ns, flags & AT_SYMLINK_NOFOLLOW)
              : found_how(dirfd, path);
  }
  emit_at_result(&at, path, r != 0, saved, how);
  errno = saved;
  return r;
}

/* Binaries built against glibc before 2.33 call these for stat, lstat and
   fstatat: their headers redirected those names here, with a struct layout
   version first. */
int __xstat(int ver, const char *path, struct stat *st) {
  __typeof__(&__xstat) real = NEXT(__xstat);
  int r = real != NULL ? real(ver, path, st) : next_stat(path, st);
  int saved = errno;
  emit_open_result(path, r != 0, saved, r == 0 ? STAT_HOW(AT_FDCWD, path, st, 0) : 0);
  errno = saved;
  return r;
}

int __xstat64(int ver, const char *path, struct stat64 *st) {
  __typeof__(&__xstat64) real = NEXT(__xstat64);
  int r = real != NULL ? real(ver, path, st) : next_stat64(path, st);
  int saved = errno;
  emit_open_result(path, r != 0, saved, r == 0 ? STAT_HOW(AT_FDCWD, path, st, 0) : 0);
  errno = saved;
  return r;
}

int __lxstat(int ver, const char *path, struct stat *st) {
  __typeof__(&__lxstat) real = NEXT(__lxstat);
  int r = real != NULL ? real(ver, path, st) : next_lstat(path, st);
  int saved = errno;
  emit_open_result(path, r != 0, saved, r == 0 ? STAT_HOW(AT_FDCWD, path, st, 1) : 0);
  errno = saved;
  return r;
}

int __lxstat64(int ver, const char *path, struct stat64 *st) {
  __typeof__(&__lxstat64) real = NEXT(__lxstat64);
  int r = real != NULL ? real(ver, path, st) : next_lstat64(path, st);
  int saved = errno;
  emit_open_result(path, r != 0, saved, r == 0 ? STAT_HOW(AT_FDCWD, path, st, 1) : 0);
  errno = saved;
  return r;
}

int __fxstatat(int ver, int dirfd, const char *path, struct stat *st, int flags) {
  __typeof__(&__fxstatat) real = NEXT(__fxstatat);
  if (real == NULL) return fstatat(dirfd, path, st, flags);
  if (stats_descriptor(path, flags)) return real(ver, dirfd, path, st, flags);
  struct at_path at;
  at_path_begin(&at, dirfd, path);
  int r = real(ver, dirfd, path, st, flags);
  int saved = errno;
  emit_at_result(&at, path, r != 0, saved,
                 r == 0 ? STAT_HOW(dirfd, path, st, flags & AT_SYMLINK_NOFOLLOW) : 0);
  errno = saved;
  return r;
}

int __fxstatat64(int ver, int dirfd, const char *path, struct stat64 *st, int flags) {
  __typeof__(&__fxstatat64) real = NEXT(__fxstatat64);
  if (real == NULL) return fstatat64(dirfd, path, st, flags);
  if (stats_descriptor(path, flags)) return real(ver, dirfd, path, st, flags);
  struct at_path at;
  at_path_begin(&at, dirfd, path);
  int r = real(ver, dirfd, path, st, flags);
  int saved = errno;
  emit_at_result(&at, path, r != 0, saved,
                 r == 0 ? STAT_HOW(dirfd, path, st, flags & AT_SYMLINK_NOFOLLOW) : 0);
  errno = saved;
  return r;
}

ssize_t readlinkat(int dirfd, const char *path, char *buf, size_t n) {
  struct at_path at;
  at_path_begin(&at, dirfd, path);
  ssize_t r = NEXT(readlinkat)(dirfd, path, buf, n);
  int saved = errno;
  const int found = r >= 0 || (extended_records && saved == EINVAL);
  emit_at_result(&at, path, !found, saved, found ? found_how(dirfd, path) : 0);
  errno = saved;
  return r;
}

DIR *fdopendir(int fd) {
  DIR *r = NEXT(fdopendir)(fd);
  int saved = errno;
  if (r != NULL) {
    char dir[VCACHE_RECORD_MAX];
    size_t used = dirfd_prefix(fd, dir, sizeof dir);
    if (used == 0) {
      mark_incomplete();
    } else {
      if (used > 1) --used;  /* the separator dirfd_prefix adds, unless this is "/" */
      dir[used] = '\0';
      emit(extended_records ? 'E' : 'D', dir);
    }
  }
  errno = saved;
  return r;
}

/* After a change of root every absolute record names a file inside the new
   root, which a reader would check outside it, and the log's own name now
   resolves inside it too. So the log's directory is held open across the
   call, and a successful one leaves the marker in the directory the reader
   looks in. A failed call changes nothing and leaves none. */
int chroot(const char *path) {
  ensure_log();
  const char *log = log_path();
  if (log == NULL) return NEXT(chroot)(path);
  char dir[PATH_MAX];
  const char *base = strrchr(log, '/') + 1;
  size_t dir_len = (size_t)(base - log);
  int dir_fd = -1;
  if (dir_len < sizeof dir) {
    memcpy(dir, log, dir_len);
    dir[dir_len] = '\0';
    dir_fd = (int)syscall(SYS_openat, AT_FDCWD, dir, O_PATH | O_DIRECTORY | O_CLOEXEC);
  }
  int r = NEXT(chroot)(path);
  int saved = errno;
  if (r == 0) {
    if (trace_mode != VCACHE_TRACE_TEXT) mark_incomplete();
    static const char suffix[] = ".incomplete";
    char marker[PATH_MAX];
    size_t n = strlen(base);
    int fd = -1;
    if (dir_fd >= 0 && n + sizeof suffix <= sizeof marker) {
      memcpy(marker, base, n);
      memcpy(marker + n, suffix, sizeof suffix);
      fd = (int)syscall(SYS_openat, dir_fd, marker, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    }
    if (fd >= 0) syscall(SYS_close, fd); else write_incomplete_sentinel();
  }
  if (dir_fd >= 0) syscall(SYS_close, dir_fd);
  errno = saved;
  return r;
}

/* glibc has had a wrapper since 2.43; before it, a call is a raw syscall.
   Defined whatever headers the tracer is built against: a tracer built on an
   older glibc is still loaded into programs linked against a newer one, which
   would otherwise open files through it unseen. struct open_how is declared
   only from 2.43, so it is forward-declared and read in the kernel's layout:
   the u64 open flags, the mode, then the u64 resolve flags. Any RESOLVE_ flag
   resolves the path in a way no record states -- RESOLVE_IN_ROOT inside the
   directory, as a sysroot -- so the trace says so with a Q, which no reader
   filters by the path it names: /sys in a sysroot is the sysroot's file. */
struct open_how;
int openat2(int dirfd, const char *path, const struct open_how *how, size_t size);
int openat2(int dirfd, const char *path, const struct open_how *how, size_t size) {
  __typeof__(&openat2) real = NEXT(openat2);
  if (real == NULL) {
    errno = ENOSYS;
    return -1;
  }
  const char *how_bytes = maybe_null((const char *)how);
  uint64_t flags = 0, resolve = 0;
  if (how_bytes != NULL && size >= sizeof flags) memcpy(&flags, how_bytes, sizeof flags);
  if (how_bytes != NULL && size >= 3 * sizeof resolve) {
    memcpy(&resolve, how_bytes + 2 * sizeof resolve, sizeof resolve);
  }
  struct at_path at;
  at_path_begin(&at, dirfd, path);
  int r = real(dirfd, path, how, size);
  int saved = errno;
  int access = opened_how(r, (int)flags, r >= 0 && creation_proven((int)flags));
  if (resolve != 0) access |= VCACHE_ACCESS_UNRESOLVABLE;
  emit_at_result(&at, path, r < 0, saved, access);
  errno = saved;
  return r;
}
