// -*- Mode: C++; c-basic-offset: 2; indent-tabs-mode: nil -*-
#include <fcntl.h>
#include <unistd.h>
#include <sys/types.h>
#include <pthread.h>
#include <inttypes.h>
#include <stdlib.h>
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <bitset>
#include <deque>
#include <functional>
#include <memory>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "tracing/altvarint_codec.h"
#include "tracing/malloc_trace_encoder.h"
#include "common/fd-input-mapper.h"
#include "common/mem-stream.h"

using tcmalloc::AltVarintCodec;
using tcmalloc::MallocTraceEncoder;

static void panic(const char *reason) {
  fprintf(stderr, "%s\n", reason);
  abort();
}

struct BufEvent {
  uint64_t ts;
  uint64_t cpu;
  uint64_t thread_id;
  uint64_t size;
};

class EvCounter : public MemStream {
public:
  EvCounter(Mapper* mapper) : MemStream(mapper) {}
  ~EvCounter() {}

  size_t mallocs{};
  size_t frees{};
  size_t sized_frees{};
  size_t reallocs{};
  size_t memaligns{};
  size_t misc{};
  size_t barriers{};

  const char* last_buf;

  static constexpr uint64_t kMaxCpus = 512;
  std::bitset<kMaxCpus> seen_cpus;
  bool cpu_too_high{};

  uint64_t min_ts{UINT64_MAX};
  uint64_t max_ts{0};

  void note_cpu(uint64_t cpu) {
    if (cpu >= kMaxCpus) {
      cpu_too_high = true;
    } else {
      seen_cpus.set(cpu);
    }
  }

  void check_magic();
  bool process_one();
};

void EvCounter::check_magic() {
  uint32_t magic;
  const char* magic_ptr = advance_by(sizeof(magic));
  memcpy(&magic, magic_ptr, sizeof(magic));
  if (magic != MallocTraceEncoder::kMagic) {
    panic("bad trace magic");
  }
}

bool EvCounter::process_one() {
  if (!has_more()) {
    return false;
  }

  uint64_t first_word;
  uint64_t second_word;
  uint64_t third_word;
  bool ok = try_read_varint(&first_word);
  if (!ok) {
    return false;
  }
  unsigned evtype = MallocTraceEncoder::DecodeType(first_word);

  int extra_words = 0;

  switch (evtype) {
  case MallocTraceEncoder::kEventDeath:
    extra_words = 1;
    break;
  case MallocTraceEncoder::kEventBuf:
    extra_words = 2;
    last_buf = get_ptr();
    break;
  case MallocTraceEncoder::kEventEnd:
    fprintf(stderr, "found end\n");
    return false;
    break;
  case MallocTraceEncoder::kEventSyncBarrier:
    extra_words = 1;
    break;
  case MallocTraceEncoder::kEventMalloc:
    mallocs++;
    break;
  case MallocTraceEncoder::kEventFree:
    frees++;
    break;
  case MallocTraceEncoder::kEventFreeSized:
    sized_frees++;
    break;
  case MallocTraceEncoder::kEventTok:
    extra_words = 1;
    break;
  case MallocTraceEncoder::kEventRealloc:
    extra_words = 1;
    reallocs++;
    break;
  case MallocTraceEncoder::kEventMemalign:
    extra_words = 1;
    memaligns++;
    break;
  case MallocTraceEncoder::kEventMisc:
    extra_words = 2;
    misc++;
    break;
  default:
    printf("unknown type: %u\n", evtype);
    abort();
  }

  if (extra_words > 0) {
    ok = try_read_varint(&second_word);
    if (!ok) {
      return false;
    }
    if (extra_words > 1) {
      assert(extra_words == 2);
      ok = try_read_varint(&third_word);
      if (!ok) {
        return false;
      }
    }
  }

  if (evtype == MallocTraceEncoder::kEventBuf) {
    BufEvent buf;
    MallocTraceEncoder::DecodeBuffer(&buf, first_word, second_word, third_word);
    note_cpu(buf.cpu);
    if (buf.ts < min_ts) min_ts = buf.ts;
    if (buf.ts > max_ts) max_ts = buf.ts;
  }

  if (evtype == MallocTraceEncoder::kEventMisc) {
    // Skip misc event's payload.
    BufEvent buf;
    MallocTraceEncoder::DecodeMisc(&buf, first_word, second_word, third_word);
    advance_by(buf.size);
  }

  unrealize_up_to(get_ptr());

  return true;
}


int main(int argc, char **argv) {
  int fd = 0;

  // Note, FDInputMapper reads input (rather than mmap-ing it), so
  // that stdin can be pipe (e.g. from lz4 -dc).
  FDInputMapper m(fd);
  EvCounter counter(&m);
  counter.check_magic();
  while (counter.process_one()) {
    // nothing
  }
  printf("mallocs = %zu\n", counter.mallocs);
  printf("frees = %zu\n", counter.frees);
  printf("sized_frees = %zu\n", counter.sized_frees);
  printf("reallocs = %zu\n", counter.reallocs);
  printf("memaligns = %zu\n", counter.memaligns);
  printf("misc = %zu\n", counter.misc);
  printf("distinct cpus = %zu%s\n", counter.seen_cpus.count(),
         counter.cpu_too_high ? " (+ some cpu ids >= 512: too high)" : "");

  if (counter.min_ts <= counter.max_ts) {
    // Timestamps are in nanoseconds.
    printf("duration = %.9f seconds\n", (counter.max_ts - counter.min_ts) * 1e-9);
  }

  // Note, realloc frees one allocation and makes another.
  printf("left allocated = %zu\n", counter.mallocs + counter.memaligns - counter.frees - counter.sized_frees);
  printf("last_buf offset: %llu, total_size: %llu\n",
         (unsigned long long)(counter.last_buf - m.GetBegin()),
         (unsigned long long)(counter.get_ptr() - m.GetBegin()));
  return 0;
}
