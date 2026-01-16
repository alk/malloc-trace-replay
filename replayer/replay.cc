// -*- Mode: C++; c-basic-offset: 2; indent-tabs-mode: nil -*-
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <malloc.h>
#include <assert.h>

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <vector>

#include "common/instruction.h"

#include "common/fd-input-mapper.h"
#include "replayer/thread-contexts.h"

#ifdef __GNUC__
#define PREDICT_TRUE(x) __builtin_expect(!!(x), 1)
#define PREDICT_FALSE(x) __builtin_expect(!!(x), 0)
#else
#define PREDICT_TRUE(x) (x)
#define PREDICT_FALSE(x) (x)
#endif

extern "C" void MallocExtension_GetStats(char* buffer, int buffer_length) __attribute__((weak));

extern "C" void dump_malloc_stats() {
  static char buffer[128 << 10];
  MallocExtension_GetStats(buffer, sizeof(buffer));
  printf("%s\n", buffer);
}


// Registers are dense (postprocess always hands out lowest free one),
// so the highest register used is about the peak count of live
// objects. We reserve space for plenty of them. It's MAP_NORESERVE
// mapping, so only pages actually used get backed by memory.
static constexpr uint64_t kMaxRegisters = uint64_t{1} << 32;
static void** registers;

// Building with -DNOOP_MALLOC replaces malloc calls with no-ops. Which
// is handy to measure replay loop's own overhead (reading and
// dispatching instructions), i.e. to see how much of replay time is
// actually spent in malloc.
#ifdef NOOP_MALLOC

extern "C" {
  void* some_location[2];
}

#define malloc(a) ((a), (reinterpret_cast<void *>(&some_location[0])))
#define free(a) do {(void)(a);} while (0)
#define realloc(a, b) malloc(b)
#define memalign(a, b) malloc(b)

#endif

static constexpr uint64_t kInvalidThreadId = static_cast<uint64_t>(int64_t{-1});
static uint64_t current_thread_id = kInvalidThreadId;

// See thread-contexts.h. Can be disabled with --no-thread-switch, in
// which case all events are replayed with replayer's own thread's
// malloc state.
static bool switch_thread_contexts = true;

// How we touch memory of newly allocated chunks (see --touch).
enum class TouchMode {
  kNone,   // don't touch at all
  kPages,  // write one byte in every page (default)
  kFull,   // memset whole chunk
};
static TouchMode touch_mode = TouchMode::kPages;

// See --wait-at-exit.
static bool wait_at_exit = false;

static size_t thread_switches;
static uint64_t last_cpu = 0xffffff;
static uint64_t last_ts;
static size_t cpu_switches;
static size_t ts_updates;

static size_t larger_mallocs;
static size_t smaller_mallocs;
static size_t memaligns;

static size_t total_in_use;
static size_t max_in_use;

static void handle_switch_thread(uint64_t thread_id) {
  assert(current_thread_id != thread_id);
  assert(thread_id != kInvalidThreadId);

  current_thread_id = thread_id;
  if (switch_thread_contexts) {
    SwitchToThread(thread_id);
  }

  thread_switches++;
}

static void handle_kill_thread() {
  assert(current_thread_id != kInvalidThreadId);
  if (switch_thread_contexts) {
    KillCurrentThread();
  }
  current_thread_id = kInvalidThreadId;
}

size_t allocated_count;

static constexpr size_t kLargeThreshold = 1 << 20;

static void count_malloc(size_t sz) {
  if (sz >= kLargeThreshold) {
    larger_mallocs++;
  } else {
    smaller_mallocs++;
  }
}

// Touching memory simulates program actually using what it
// allocates (page faults, RSS). Note, for larger chunks fully memset-ing
// them can easily dominate replay time, so by default we only write
// one byte per page, which still faults all the pages in.
static void touch_malloced(void* ptr, size_t size) {
#ifndef NOOP_MALLOC
  if (size == 0 || touch_mode == TouchMode::kNone) {
    return;
  }
  if (size < 4096) {
    memset(ptr, 0, std::min<size_t>(size, 8));
    return;
  }
  if (touch_mode == TouchMode::kFull) {
    memset(ptr, 0, size);
    return;
  }
  volatile char* p = static_cast<char*>(ptr);
  for (size_t off = 0; off < size; off += 4096) {
    p[off] = 0;
  }
  // ptr is not necessarily page-aligned, so the above might have
  // missed the last page.
  p[size - 1] = 0;
#endif
}

static void bump_in_use(void* ptr) {
  if (!ptr) {
    return;
  }
  total_in_use += malloc_usable_size(ptr);
  if (total_in_use > max_in_use) {
    max_in_use = total_in_use;
  }
}

static void check_register(uint64_t reg) {
  if (PREDICT_FALSE(reg >= kMaxRegisters)) {
    fprintf(stderr, "register %llu is out of range (trace needs more than %llu registers)\n",
            (unsigned long long)reg, (unsigned long long)kMaxRegisters);
    abort();
  }
}

static void replay_instruction(const Instruction& i) {
  auto reg = i.reg;
  check_register(reg);
  switch (i.type) {
  case Instruction::Type::MALLOC: {
    allocated_count++;
    auto ptr = malloc(i.malloc.size);
    if (ptr == nullptr) {
      abort();
    }
    if (registers[reg] != nullptr) {
      fprintf(stderr, "malloc into register %llu which is still in use\n", (unsigned long long)reg);
      abort();
    }
    count_malloc(i.malloc.size);
    registers[reg] = ptr;
    touch_malloced(ptr, i.malloc.size);
    bump_in_use(ptr);
    break;
  }
  case Instruction::Type::FREE: {
    // Note, register can legitimately be null here (e.g. realloc to 0
    // size could have returned null).
    total_in_use -= malloc_usable_size(registers[reg]);
    free(registers[reg]);
    registers[reg] = nullptr;
    allocated_count--;
    break;
  }
  case Instruction::Type::MEMALIGN: {
    allocated_count++;
    memaligns++;
    auto ptr = memalign(i.malloc.align, i.malloc.size);
    if (ptr == nullptr) {
      abort();
    }
    registers[reg] = ptr;
    count_malloc(i.malloc.size);
    touch_malloced(ptr, i.malloc.size);
    bump_in_use(ptr);
    break;
  }
  case Instruction::Type::REALLOC: {
    auto old_reg = reg;
    auto new_reg = i.realloc.new_reg;
    check_register(new_reg);
    auto new_size = i.realloc.new_size;
    if (registers[old_reg]) {
      total_in_use -= malloc_usable_size(registers[old_reg]);
    }
    // Note, realloc to 0 size can legitimately return null.
    auto ptr = realloc(registers[old_reg], new_size);
    count_malloc(new_size);
    registers[old_reg] = nullptr;
    registers[new_reg] = ptr;
    bump_in_use(ptr);
    break;
  }
  case Instruction::Type::FREE_SIZED: {
    allocated_count--;
    total_in_use -= malloc_usable_size(registers[reg]);
    free(registers[reg]);
    registers[reg] = nullptr;
    break;
  }
  case Instruction::Type::KILL_THREAD:
    handle_kill_thread();
    break;
  case Instruction::Type::SWITCH_THREAD:
    handle_switch_thread(i.switch_thread.thread_id);
    break;
  case Instruction::Type::SET_TS_CPU:
    cpu_switches += int(i.ts_cpu.cpu != last_cpu);
    ts_updates++;
    last_cpu = i.ts_cpu.cpu;
    last_ts = i.ts_cpu.ts;
    break; // do nothing
  default:
    abort();
  }
}

static uint64_t nanos() {
  struct timeval tv;
  int rv = gettimeofday(&tv, nullptr);
  if (rv != 0) {
    perror("gettimeofday");
    abort();
  }
  return (tv.tv_usec + uint64_t{1000000} * tv.tv_sec) * uint64_t{1000};
}

static void mmap_registers() {
  size_t size_needed = sizeof(void *) * kMaxRegisters;
  auto mmap_result = mmap(0, size_needed,
                          PROT_READ|PROT_WRITE,
                          MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE,
                          0, 0);
  if (mmap_result == MAP_FAILED) {
    // Note, with strict overcommit (vm.overcommit_memory=2) NORESERVE
    // is ignored, so this reservation may fail.
    perror("mmap of registers space");
    abort();
  }
  registers = static_cast<void **>(mmap_result);
}

static void usage(const char* argv0) {
  fprintf(stderr,
          "Usage: %s [options] [instructions-file]\n"
          "\n"
          "Replays instructions (produced by postprocess) from given file or\n"
          "stdin.\n"
          "\n"
          "Options:\n"
          "  --touch=MODE        how to touch newly allocated memory:\n"
          "                      none, pages (one byte per page; default)\n"
          "                      or full (memset whole chunk)\n"
          "  --no-thread-switch  replay all threads' events with replayer's own\n"
          "                      thread's malloc state (see\n"
          "                      replayer/thread-contexts.h)\n"
          "  --wait-at-exit      wait for a line on the terminal before exiting\n"
          "                      (e.g. to inspect process' memory)\n"
          "  -h, --help          show this help\n",
          argv0);
}

// Returns input file name (or nullptr for stdin).
static const char* parse_args(int argc, char** argv) {
  enum { kOptTouch = 256, kOptNoThreadSwitch, kOptWaitAtExit };
  static const struct option long_options[] = {
    {"touch", required_argument, nullptr, kOptTouch},
    {"no-thread-switch", no_argument, nullptr, kOptNoThreadSwitch},
    {"wait-at-exit", no_argument, nullptr, kOptWaitAtExit},
    {"help", no_argument, nullptr, 'h'},
    {nullptr, 0, nullptr, 0},
  };

  int opt;
  while ((opt = getopt_long(argc, argv, "h", long_options, nullptr)) != -1) {
    switch (opt) {
    case kOptTouch:
      if (strcmp(optarg, "none") == 0) {
        touch_mode = TouchMode::kNone;
      } else if (strcmp(optarg, "pages") == 0) {
        touch_mode = TouchMode::kPages;
      } else if (strcmp(optarg, "full") == 0) {
        touch_mode = TouchMode::kFull;
      } else {
        fprintf(stderr, "unknown --touch mode: %s\n", optarg);
        usage(argv[0]);
        exit(1);
      }
      break;
    case kOptNoThreadSwitch:
      switch_thread_contexts = false;
      break;
    case kOptWaitAtExit:
      wait_at_exit = true;
      break;
    case 'h':
      usage(argv[0]);
      exit(0);
    default:
      usage(argv[0]);
      exit(1);
    }
  }

  if (argc - optind > 1) {
    usage(argv[0]);
    exit(1);
  }
  return optind < argc ? argv[optind] : nullptr;
}

char buffer[16 << 20];
char *buf_ptr = buffer;
char *buf_end = buffer;

const int kMinReadAmount = 1024;
const int kMinBufSizeToRebase = kMinReadAmount;

static void refill_buffer(int fd) {
  if (buffer + sizeof(buffer) - buf_end < kMinBufSizeToRebase) {
    int amount = buf_end - buf_ptr;
    memcpy(buffer, buf_ptr, amount);
    buf_ptr = buffer;
    buf_end = buf_ptr + amount;
  }
  int rv;
  int total_read = 0;
  do {
    rv = read(fd, buf_end, buffer + sizeof(buffer) - buf_end);
    if (rv < 0) {
      if (errno == EINTR) {
        continue;
      }
      perror("read");
      abort();
    }
    if (rv == 0) {
      break;
    }
    total_read += rv;
    buf_end += rv;
  } while (total_read < kMinReadAmount);
}

static inline __attribute__((always_inline)) bool buffer_read(int fd, void* ptr, size_t amount) {
  if (buf_ptr + amount > buf_end) {
    refill_buffer(fd);
    if (buf_ptr + amount > buf_end) {
      return false;
    }
  }
  memcpy(ptr, buf_ptr, amount);
  buf_ptr += amount;
  return true;
}

int main(int argc, char **argv) {
  const char* input = parse_args(argc, argv);

  mmap_registers();
  if (switch_thread_contexts) {
    InitThreadContexts();
  }

  int fd = 0;

  if (input != nullptr) {
    fd = open(input, O_RDONLY);
    if (fd < 0) {
      perror("open");
      abort();
    }
  }

  // if our input is pipe from some decompressor, larger pipe buffer
  // is good idea
#ifdef F_SETPIPE_SZ
  fcntl(fd, F_SETPIPE_SZ, 1 << 20);

  fcntl(fd, F_SETPIPE_SZ, 4 << 20);

  fcntl(fd, F_SETPIPE_SZ, 32 << 20);
#endif

  printf("will%s switch thread contexts\n",
         switch_thread_contexts ? "" : " not");

  uint64_t nanos_start = nanos();
  uint64_t printed_instructions = 0;
  uint64_t total_instructions = 0;

  Instruction next_instr(0);
  bool ok = buffer_read(fd, &next_instr, sizeof(Instruction));
  if (!ok) abort();
  Instruction instr(0);
  while (true) {
    memcpy(&instr, &next_instr, sizeof(instr));
    bool ok = buffer_read(fd, &next_instr, sizeof(Instruction));
    if (!ok) {
      break;
    }
    if (next_instr.type == Instruction::Type::MALLOC
        || next_instr.type == Instruction::Type::FREE
        || next_instr.type == Instruction::Type::FREE_SIZED
        || next_instr.type == Instruction::Type::MEMALIGN
        || next_instr.type == Instruction::Type::REALLOC) {
      __builtin_prefetch(registers + next_instr.reg, 0, 3);
    }

    replay_instruction(instr);

    total_instructions += 1;

    if (total_instructions - printed_instructions > (4 << 20)) {
      uint64_t total_nanos = nanos() - nanos_start;
      printed_instructions = total_instructions;
      printf("\rtotal_instructions = %lld; rate = %f ops/sec; live threads: %d; ~last reg: %d; total_in_use: %zu (max %g GiB)         \b\b\b\b\b\b\b\b\b",
             (long long)total_instructions,
             (double)total_instructions * 1E9 / total_nanos,
             (int)LiveThreadContexts(),
             (int)next_instr.reg,
             total_in_use,
             max_in_use / (double)(1<<30));
      fflush(stdout);
    }
  }

  replay_instruction(next_instr);
  total_instructions++;

  printf("\nprocessed total %lld malloc ops (aka instructions)\n",
         (long long) total_instructions);

  printf("total thread switches %zu\n", thread_switches);
  printf("total cpu switches %zu\n", cpu_switches);
  printf("total ts updates %zu\n", ts_updates);

  printf("allocated still: %llu\n", (unsigned long long)allocated_count);
  printf("in use still: %zu bytes (max %zu bytes)\n", total_in_use, max_in_use);

  printf("larger_mallocs: %zu\n", larger_mallocs);
  printf("smaller_mallocs: %zu\n", smaller_mallocs);
  printf("memaligns: %zu\n", memaligns);

  if (MallocExtension_GetStats != nullptr) {
    dump_malloc_stats();
  }
  if (wait_at_exit) {
    // Note, stdin may be our input, so we read from the terminal.
    printf("press enter to exit...\n");
    fflush(stdout);
    FILE* tty = fopen("/dev/tty", "r");
    if (tty != nullptr) {
      (void)fgetc(tty);
      fclose(tty);
    }
  }

  return 0;
}
