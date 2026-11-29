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
#include <sys/stat.h>
#include <sys/time.h>
#include <getopt.h>
#include <errno.h>
#include <math.h>

#include <deque>
#include <functional>
#include <memory>
#include <queue>
#include <unordered_set>
#include <vector>
#include <time.h>
#include <utility>
#include <sys/mman.h>
#include <signal.h>

#include <boost/intrusive/unordered_set.hpp>

#include "decoder/events-serializer.h"
#include "decoder/id_tree.h"
#include "common/instruction.h"

static void pabort(const char *t) {
  perror(t);
  // abort();
  asm volatile ("int $3");
}

class PrintReceiver : public EventsReceiver {
public:
  PrintReceiver(EventsReceiver* target) : target_(target) {}
  ~PrintReceiver() {}

  void KillCurrentThread() override {
    printf("KillCurrentThread\n");
    target_->KillCurrentThread();
  }
  void SwitchThread(uint64_t thread_id) override {
    printf("SwitchThread(%zu)\n", (size_t)thread_id);
    target_->SwitchThread(thread_id);
  }
  void SetTS(uint64_t ts, uint64_t cpu) override {
    printf("SetTS(%zu, %zu)\n", (size_t)ts, (size_t)cpu);
    target_->SetTS(ts, cpu);
  }
  void Malloc(uint64_t tok, uint64_t size) override {
    printf("Malloc(%zu, %zu)\n", (size_t)tok, (size_t)size);
    target_->Malloc(tok, size);
  }
  void Memalign(uint64_t tok, uint64_t size, uint64_t align) override {
    printf("Memalign(%zu, %zu, %zu)\n", (size_t)tok, (size_t)size, (size_t)align);
    target_->Memalign(tok, size, align);
  }
  void Realloc(uint64_t old_tok,
               uint64_t new_tok, uint64_t new_size) override {
    printf("Realloc(%zu, %zu, %zu)\n",
           (size_t)old_tok, (size_t)new_tok, (size_t)new_size);
    target_->Realloc(old_tok, new_tok, new_size);
  }
  void Free(uint64_t tok) override {
    printf("Free(%zu)\n", (size_t)tok);
    target_->Free(tok);
  }
  void FreeSized(uint64_t tok) override {
    printf("FreeSized(%zu)\n", (size_t)tok);
    target_->FreeSized(tok);
  }
  void Barrier() override {
    printf("Barrier\n");
    target_->Barrier();
  }
  bool HasAllocated(uint64_t tok) override {
    return target_->HasAllocated(tok);
  }
  void Misc(const char* start, size_t size) override {
    target_->Misc(start, size);
  }
  bool ShouldStop() override {
    return target_->ShouldStop();
  }

private:
  EventsReceiver* const target_;
};

using namespace boost::intrusive;

class AllocatedMap {
public:
  struct Element : public boost::intrusive::unordered_set_base_hook<> {
    uint64_t token;
    uint64_t reg;
    uint64_t size;
  };
  struct TokenHasher {
    size_t operator()(uint64_t x) const {
      // return x * UINT64_C(0x924924924924925); // yes, it's prime!
      return x;
    }
  };
  struct ElementHasher {
    size_t operator()(const Element& x) const {
      return TokenHasher{}(x.token);
    }
  };
  struct TokenEq {
    bool operator()(uint64_t token, const Element& b) {
      return token == b.token;
    }
  };
  struct ElementEq {
    bool operator()(const Element& a, const Element& b) {
      return a.token == b.token;
    }
  };

  AllocatedMap();

  Element* Lookup(uint64_t token);
  void Erase(Element *e);
  void Insert(uint64_t token, uint64_t reg, uint64_t size);
  size_t Size() {
    return set_.size();
  }

  template <typename T>
  void EachElement(const T& body) {
    for (auto &element : set_) {
      Element* ptr = &element;
      body(ptr);
    }
  }

private:
  typedef unordered_multiset<Element,
                             // key_of_value<ElemenKeyOp>,
                             power_2_buckets<true>,
                             hash<ElementHasher>, equal<ElementEq>> set_type;

  static constexpr size_t kMinBucketSize = 16 << 10;
  static_assert((kMinBucketSize & (kMinBucketSize - 1)) == 0, "kMinBucketSize is power of 2");

  static constexpr size_t kBucketsAmount = size_t{64} << 30;
  static set_type::bucket_type* AllocateBuckets() {
    auto mmap_result = mmap(nullptr, kBucketsAmount,
                            PROT_READ|PROT_WRITE,
                            MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE, 0, 0);
    if (mmap_result == MAP_FAILED) {
      pabort("mmap");
    }
    return new (mmap_result) set_type::bucket_type[kMinBucketSize];
  }
  struct DeallocateBuckets {
    void operator ()(set_type::bucket_type* ptr) {
      munmap(ptr, kBucketsAmount);
    }
  };

  size_t buckets_size_{kMinBucketSize};
  const std::unique_ptr<set_type::bucket_type, DeallocateBuckets> buckets_;
  set_type set_;
};

AllocatedMap::AllocatedMap() : buckets_(AllocateBuckets()),
                               set_(set_type::bucket_traits(buckets_.get(), kMinBucketSize)) {
}

AllocatedMap::Element* AllocatedMap::Lookup(uint64_t token) {
  auto it = set_.find(token, TokenHasher{}, TokenEq{});
  if (it == set_.end()) {
    return nullptr;
  }
  return &*it;
}

void AllocatedMap::Erase(AllocatedMap::Element* e) {
  set_.erase(set_.iterator_to(*e));
  delete e;
}

void AllocatedMap::Insert(uint64_t token, uint64_t reg, uint64_t size) {
  assert(Lookup(token) == nullptr);
  if (set_.size() > buckets_size_ / 2) {
    new (buckets_.get() + buckets_size_) set_type::bucket_type[buckets_size_];
    buckets_size_ *= 2;
    set_.rehash(set_type::bucket_traits(buckets_.get(), buckets_size_));
  }
  auto e = new Element;
  e->token = token;
  e->reg = reg;
  e->size = size;
  set_.insert(*e);
}

uint64_t nanos() {
  struct timeval tv;
  int rv = gettimeofday(&tv, nullptr);
  if (rv != 0) {
    perror("gettimeofday");
    abort();
  }
  return (tv.tv_usec + uint64_t{1000000} * tv.tv_sec) * uint64_t{1000};
}

struct Options {
  // Skip (i.e. drop all allocations made in) first skip_events malloc
  // events or first skip_time_nanos of the trace. Objects allocated
  // there are dropped whole (including their frees and reallocs). 0
  // means no skipping. At most one of those is set.
  uint64_t skip_events{};
  uint64_t skip_time_nanos{};
  // Limits on the number of malloc events and on trace time (both
  // after the skipped part). 0 means no limit.
  uint64_t max_events{};
  uint64_t max_time_nanos{};

  // Allocations are sampled by hashing their tokens. Allocation is
  // kept if its fingerprint is below some threshold. Which is fixed
  // for kCount, and depends on allocation's size for kBytes.
  enum class SampleMode { kAll, kCount, kBytes };
  SampleMode sample_mode{SampleMode::kAll};
  uint64_t sample_threshold{};
  double sample_bytes_period{};
  uint64_t sample_seed{};

  // Emit frees of all objects still live at the end.
  bool free_at_end{};
};

static constexpr double kTwoTo64 = 18446744073709551616.0;

// splitmix64's finalizer. Good enough mixing for sequential tokens.
static uint64_t mix64(uint64_t x) {
  x ^= x >> 30;
  x *= UINT64_C(0xbf58476d1ce4e5b9);
  x ^= x >> 27;
  x *= UINT64_C(0x94d049bb133111eb);
  x ^= x >> 31;
  return x;
}

class SimpleReceiver : public EventsReceiver {
public:
  SimpleReceiver(FILE *out, const Options& opts)
    : out_(out), opts_(opts),
      seed_mix_(mix64(opts.sample_seed + UINT64_C(0x9e3779b97f4a7c15))) {}
  ~SimpleReceiver() noexcept override {
    fprintf(stderr, "left allocated: %zu\n", allocated_.Size() - unsampled_live_);
  }

  void KillCurrentThread() override;
  void SwitchThread(uint64_t thread_id) override;
  void SetTS(uint64_t ts, uint64_t cpu) override;
  void Malloc(uint64_t tok, uint64_t size) override;
  void Memalign(uint64_t tok, uint64_t size, uint64_t align) override;
  void Realloc(uint64_t old_tok,
               uint64_t new_tok, uint64_t new_size) override;
  void Free(uint64_t tok) override;
  void FreeSized(uint64_t tok) override;
  void Barrier() override;
  bool HasAllocated(uint64_t tok) override;
  bool ShouldStop() override { return stopped_; }

  void Misc(const char* start, size_t size) override {
    // Note, stderr, since stdout can be our output.
    fprintf(stderr, "Got misc: %.*s\n", (int)size, start);
  }

  void DumpAllDeallocations() {
    int count = 0;
    allocated_.EachElement([this, &count] (AllocatedMap::Element* el) {
        if (el->reg == kUnsampledReg) {
          return;
        }
        Instruction f(Instruction::Type::FREE);
        f.reg = el->reg;
        dump(f);
        count++;
      });
    fprintf(stderr, "\n\nFreed %d remaining map elements\n", count);
  }

  // Marks unsampled allocations in allocated_ (they're still tracked
  // since serializer needs HasAllocated for ordering frees).
  static constexpr uint64_t kUnsampledReg = ~uint64_t{0};
  static constexpr uint64_t kInvalidThreadID = ~uint64_t{0};

private:
  FILE* out_;
  const Options opts_;
  const uint64_t seed_mix_;
  IdTree ids_space_;
  AllocatedMap allocated_;
  // Unsampled (incl. skipped) objects that are currently live.
  size_t unsampled_live_{};
  uint64_t unsampled_live_bytes_{};

  // Thread switches and timestamps are emitted lazily, just before
  // the next actual malloc instruction. So that unsampled events
  // don't produce runs of useless switches.
  uint64_t cur_thread_{kInvalidThreadID};
  uint64_t cur_ts_{};
  uint64_t cur_cpu_{};
  uint64_t out_thread_{kInvalidThreadID};
  uint64_t out_ts_{};
  uint64_t out_cpu_{};
  // Threads which were switched to in the output (and not yet
  // killed). Kill of a thread which never made it into output is
  // skipped.
  std::unordered_set<uint64_t> out_threads_;

  bool have_first_ts_{};
  uint64_t first_ts_{};
  bool skipping_{opts_.skip_events != 0 || opts_.skip_time_nanos != 0};
  uint64_t window_start_ts_{};
  bool stopped_{};
  const char* stop_reason_{};

  uint64_t start_nanos_{nanos()};
  uint64_t printed_instructions_{};

public:
  size_t mallocs{};
  size_t frees{};
  size_t sized_frees{};
  size_t reallocs{};
  size_t memaligns{};
  size_t barriers{};
  uint64_t last_ts{};
  uint64_t last_cpu{};

  // Input malloc events (malloc, memalign, realloc, frees) seen
  // after skipped part, sampled or not.
  uint64_t events_seen{};
  uint64_t allocations_seen{};
  uint64_t allocations_sampled{};
  uint64_t allocation_bytes_seen{};
  uint64_t allocation_bytes_sampled{};
  uint64_t unsampled_events{};

  // Malloc events in skipped part, and objects (allocated in skipped
  // part) live at its end.
  uint64_t skipped_events{};
  size_t live_at_window_start{};
  uint64_t live_bytes_at_window_start{};

  uint64_t total_instructions_{};

  bool stopped() const { return stopped_; }
  const char* stop_reason() const { return stop_reason_; }
  bool skipping() const { return skipping_; }
  // Trace time from first timestamp to the end of skipped part.
  uint64_t skip_time_nanos() const { return window_start_ts_ - first_ts_; }
  // Trace time from the end of skipped part to the last processed
  // timestamp.
  uint64_t trace_time_nanos() const { return last_ts - window_start_ts_; }

private:
  // Records new allocation (sampled or not). Returns its register,
  // or kUnsampledReg.
  uint64_t NewAllocation(uint64_t tok, uint64_t size);

  bool IsSampled(uint64_t tok, uint64_t size) const {
    using Mode = Options::SampleMode;
    if (opts_.sample_mode == Mode::kAll) {
      return true;
    }
    uint64_t h = mix64(tok ^ seed_mix_);
    if (opts_.sample_mode == Mode::kCount) {
      return h < opts_.sample_threshold;
    }
    // Same as tcmalloc's heap sampling: every byte is sampled with
    // probability 1/period, and allocation is kept if any of its
    // bytes is sampled. I.e. it is kept with probability
    // 1 - exp(-size/period).
    double p = -expm1(-double(size ? size : 1) / opts_.sample_bytes_period);
    double t = ldexp(p, 64);
    return t >= kTwoTo64 || h < static_cast<uint64_t>(t);
  }

  void EndSkip(uint64_t ts) {
    skipping_ = false;
    window_start_ts_ = ts;
    live_at_window_start = unsampled_live_;
    live_bytes_at_window_start = unsampled_live_bytes_;
  }

  // Called at the start of every malloc event. Returns false if the
  // event should be ignored because we hit one of the limits.
  bool Admit() {
    if (stopped_) {
      return false;
    }
    if (skipping_ && opts_.skip_events && skipped_events == opts_.skip_events) {
      EndSkip(last_ts);
    }
    if (skipping_) {
      skipped_events++;
      return true;
    }
    events_seen++;
    if (events_seen == opts_.max_events) {
      // This event is still processed, but then we stop.
      stopped_ = true;
      stop_reason_ = "--max-events";
    }
    return true;
  }

  // Emits pending thread switch and timestamp, then instruction.
  void emit(const Instruction& i) {
    if (cur_thread_ != out_thread_) {
      Instruction s(Instruction::Type::SWITCH_THREAD);
      s.switch_thread.thread_id = cur_thread_;
      dump(s);
      out_thread_ = cur_thread_;
      out_threads_.insert(cur_thread_);
    }
    if (cur_ts_ != out_ts_ || cur_cpu_ != out_cpu_) {
      Instruction t(Instruction::Type::SET_TS_CPU);
      t.ts_cpu.ts = cur_ts_;
      t.ts_cpu.cpu = cur_cpu_;
      dump(t);
      out_ts_ = cur_ts_;
      out_cpu_ = cur_cpu_;
    }
    dump(i);
  }

  void dump(const Instruction& i) {
    fwrite_unlocked(&i, 1, sizeof(i), out_);

    total_instructions_ += 1;
    if (total_instructions_ - printed_instructions_ > (4 << 20)) {
      uint64_t total_nanos = nanos() - start_nanos_;
      printed_instructions_ = total_instructions_;
      fprintf(stderr,
              "\rtotal_instructions = %lld; rate = %f ops/sec; last_ts = %f; cpu = %d         \b\b\b\b\b\b\b\b\b",
              (long long)total_instructions_,
              (double)total_instructions_ * 1E9 / total_nanos,
              last_ts * 1E-9,
              (int)last_cpu);
      fflush(stderr);
    }
  }
};

void SimpleReceiver::KillCurrentThread() {
  if (stopped_) {
    return;
  }
  if (out_threads_.erase(cur_thread_) == 0) {
    // Thread never made it into output.
    return;
  }
  if (cur_thread_ != out_thread_) {
    Instruction s(Instruction::Type::SWITCH_THREAD);
    s.switch_thread.thread_id = cur_thread_;
    dump(s);
  }
  Instruction i(Instruction::Type::KILL_THREAD);
  dump(i);
  out_thread_ = kInvalidThreadID;
}

void SimpleReceiver::SwitchThread(uint64_t thread_id) {
  cur_thread_ = thread_id;
}

void SimpleReceiver::SetTS(uint64_t ts, uint64_t cpu) {
  if (stopped_) {
    return;
  }
  if (!have_first_ts_) {
    have_first_ts_ = true;
    first_ts_ = ts;
    window_start_ts_ = ts;
  }
  if (skipping_ && opts_.skip_time_nanos && ts > first_ts_
      && ts - first_ts_ >= opts_.skip_time_nanos) {
    EndSkip(ts);
  }
  if (!skipping_ && opts_.max_time_nanos && ts > window_start_ts_
      && ts - window_start_ts_ > opts_.max_time_nanos) {
    stopped_ = true;
    stop_reason_ = "--max-time";
    // So that we report time at which we stopped.
    last_ts = ts;
    return;
  }
  cur_ts_ = ts;
  cur_cpu_ = cpu;
  last_ts = ts;
  last_cpu = cpu;
}

uint64_t SimpleReceiver::NewAllocation(uint64_t tok, uint64_t size) {
  bool keep = false;
  if (!skipping_) {
    allocations_seen++;
    allocation_bytes_seen += size;
    keep = IsSampled(tok, size);
  }
  if (!keep) {
    allocated_.Insert(tok, kUnsampledReg, size);
    unsampled_live_++;
    unsampled_live_bytes_ += size;
    unsampled_events += !skipping_;
    return kUnsampledReg;
  }
  allocations_sampled++;
  allocation_bytes_sampled += size;

  auto reg = ids_space_.allocate_id();
  allocated_.Insert(tok, reg, size);
  return reg;
}

void SimpleReceiver::Malloc(uint64_t tok, uint64_t size) {
  if (!Admit()) {
    return;
  }
  auto reg = NewAllocation(tok, size);
  if (reg == kUnsampledReg) {
    return;
  }

  Instruction m(Instruction::Type::MALLOC);
  m.reg = reg;
  m.malloc.size = size;
  emit(m);
  mallocs++;
}

void SimpleReceiver::Memalign(uint64_t tok, uint64_t size, uint64_t align) {
  if (!Admit()) {
    return;
  }
  auto reg = NewAllocation(tok, size);
  if (reg == kUnsampledReg) {
    return;
  }

  Instruction m(Instruction::Type::MEMALIGN);
  m.reg = reg;
  m.malloc.size = size;
  m.malloc.align = align;
  emit(m);
  memaligns++;
}

void SimpleReceiver::Realloc(uint64_t old_tok,
                             uint64_t new_tok, uint64_t new_size) {
  if (!Admit()) {
    return;
  }
  auto* e = allocated_.Lookup(old_tok);
  auto old_reg = e->reg;
  auto old_size = e->size;
  allocated_.Erase(e);

  // Note, realloc-ed chunk inherits sampling decision of the original
  // allocation. So chains of reallocs are either fully in or out.
  if (old_reg == kUnsampledReg) {
    allocated_.Insert(new_tok, kUnsampledReg, new_size);
    unsampled_live_bytes_ += new_size - old_size;
    unsampled_events += !skipping_;
    return;
  }

  auto new_reg = ids_space_.allocate_id();
  allocated_.Insert(new_tok, new_reg, new_size);
  ids_space_.free_id(old_reg);

  Instruction r(Instruction::Type::REALLOC);
  r.reg = old_reg;
  r.realloc.new_reg = new_reg;
  r.realloc.new_size = new_size;
  emit(r);
  reallocs++;
}

void SimpleReceiver::Free(uint64_t tok) {
  if (!Admit()) {
    return;
  }
  auto* e = allocated_.Lookup(tok);
  auto old_reg = e->reg;
  auto size = e->size;
  allocated_.Erase(e);
  if (old_reg == kUnsampledReg) {
    unsampled_live_--;
    unsampled_live_bytes_ -= size;
    unsampled_events += !skipping_;
    return;
  }
  ids_space_.free_id(old_reg);

  Instruction f(Instruction::Type::FREE_SIZED);
  f.reg = old_reg;
  f.malloc.size = size;
  emit(f);
  frees++;
}

void SimpleReceiver::FreeSized(uint64_t tok) {
  if (!Admit()) {
    return;
  }
  auto* e = allocated_.Lookup(tok);
  auto old_reg = e->reg;
  auto size = e->size;
  allocated_.Erase(e);
  if (old_reg == kUnsampledReg) {
    unsampled_live_--;
    unsampled_live_bytes_ -= size;
    unsampled_events += !skipping_;
    return;
  }
  ids_space_.free_id(old_reg);

  Instruction f(Instruction::Type::FREE_SIZED);
  f.reg = old_reg;
  f.malloc.size = size;
  emit(f);
  sized_frees++;
}

void SimpleReceiver::Barrier() {
  barriers++;
}

bool SimpleReceiver::HasAllocated(uint64_t tok) {
  return allocated_.Lookup(tok) != nullptr;
}

ConstMapper mmap_mapper(int fd) {
  struct stat st;
  int rv = fstat(fd, &st);
  if (rv < 0) {
    pabort("fstat");
  }

  auto pagesize = getpagesize();
  auto mmap_size = ((st.st_size + pagesize - 1) & ~(pagesize - 1)) + pagesize;
  auto mmap_result = mmap(nullptr, mmap_size,
                          PROT_NONE, MAP_PRIVATE|MAP_ANONYMOUS, 0, 0);
  if (mmap_result == MAP_FAILED) {
    pabort("mmap");
  }
  const char* mmap_area = static_cast<const char *>(mmap_result);
  mmap_result = mmap(mmap_result, st.st_size,
                     PROT_READ, MAP_SHARED|MAP_FIXED, fd, 0);
  if (mmap_result == MAP_FAILED) {
    pabort("mmap");
  }

  rv = madvise(mmap_result, st.st_size, MADV_SEQUENTIAL);
  if (rv < 0) {
    pabort("madvise");
  }
  return ConstMapper(mmap_area, st.st_size);
}

static void usage(const char* argv0) {
  fprintf(stderr,
          "Usage: %s [options] RAW-TRACE INSTRUCTIONS-OUTPUT\n"
          "\n"
          "Postprocesses raw (uncompressed) malloc trace into instructions\n"
          "for replay. Either file can be a pipe (e.g. /dev/stdin and\n"
          "/dev/stdout).\n"
          "\n"
          "Options:\n"
          "  --skip-events=N        drop allocations made in first N malloc\n"
          "                         events (with their reallocs and frees)\n"
          "  --skip-time=SECONDS    same, but for first SECONDS of trace time\n"
          "  --max-events=N         stop after N malloc events (mallocs,\n"
          "                         memaligns, reallocs and frees, counted\n"
          "                         before sampling and after skipped part)\n"
          "  --max-time=SECONDS     stop after given trace time (after\n"
          "                         skipped part)\n"
          "  --sample=FRACTION      keep only given fraction (0..1] of\n"
          "                         allocations, chosen by hashing their\n"
          "                         tokens\n"
          "  --sample-bytes=PERIOD  keep allocation of size S with\n"
          "                         probability 1-exp(-S/PERIOD) (like\n"
          "                         tcmalloc's heap sampling)\n"
          "  --sample-seed=N        seed for sampling hash (default 0)\n"
          "  --free-at-end          free all objects still live at the end\n"
          "                         (or when limit is hit) at the end of\n"
          "                         instructions stream\n"
          "  -h, --help             show this help\n"
          "\n"
          "Times are in seconds (fractions are ok) relative to the first\n"
          "timestamp of the trace. Reallocs inherit sampling (and skipping)\n"
          "decision of the original allocation.\n",
          argv0);
}

static uint64_t parse_u64(const char* opt, const char* arg) {
  char* end;
  errno = 0;
  unsigned long long v = strtoull(arg, &end, 0);
  if (errno != 0 || end == arg || *end != '\0' || arg[0] == '-') {
    fprintf(stderr, "bad --%s value: %s\n", opt, arg);
    exit(1);
  }
  return v;
}

static double parse_double(const char* opt, const char* arg) {
  char* end;
  errno = 0;
  double v = strtod(arg, &end);
  if (errno != 0 || end == arg || *end != '\0' || !isfinite(v)) {
    fprintf(stderr, "bad --%s value: %s\n", opt, arg);
    exit(1);
  }
  return v;
}

static uint64_t parse_positive_u64(const char* opt, const char* arg) {
  uint64_t v = parse_u64(opt, arg);
  if (v == 0) {
    fprintf(stderr, "--%s must be positive\n", opt);
    exit(1);
  }
  return v;
}

// Parses seconds and returns nanos.
static uint64_t parse_seconds(const char* opt, const char* arg) {
  double secs = parse_double(opt, arg);
  if (!(secs > 0) || secs * 1E9 >= kTwoTo64) {
    fprintf(stderr, "--%s must be positive (and sane)\n", opt);
    exit(1);
  }
  uint64_t nanos = static_cast<uint64_t>(secs * 1E9);
  return nanos ? nanos : 1;
}

// Returns input and output file names.
static std::pair<const char*, const char*> parse_args(int argc, char** argv,
                                                      Options* opts) {
  enum { kOptMaxEvents = 256, kOptMaxTime, kOptSample, kOptSampleSeed,
         kOptSampleBytes, kOptSkipEvents, kOptSkipTime, kOptFreeAtEnd };
  static const struct option long_options[] = {
    {"free-at-end", no_argument, nullptr, kOptFreeAtEnd},
    {"skip-events", required_argument, nullptr, kOptSkipEvents},
    {"skip-time", required_argument, nullptr, kOptSkipTime},
    {"sample-bytes", required_argument, nullptr, kOptSampleBytes},
    {"max-events", required_argument, nullptr, kOptMaxEvents},
    {"max-time", required_argument, nullptr, kOptMaxTime},
    {"sample", required_argument, nullptr, kOptSample},
    {"sample-seed", required_argument, nullptr, kOptSampleSeed},
    {"help", no_argument, nullptr, 'h'},
    {nullptr, 0, nullptr, 0},
  };

  using Mode = Options::SampleMode;
  bool sample_given = false;
  bool skip_given = false;
  auto check_once = [](bool* given, const char* what) {
    if (*given) {
      fprintf(stderr, "at most one %s option can be given\n", what);
      exit(1);
    }
    *given = true;
  };

  int opt;
  while ((opt = getopt_long(argc, argv, "h", long_options, nullptr)) != -1) {
    switch (opt) {
    case kOptSkipEvents:
      check_once(&skip_given, "--skip-*");
      opts->skip_events = parse_positive_u64("skip-events", optarg);
      break;
    case kOptSkipTime:
      check_once(&skip_given, "--skip-*");
      opts->skip_time_nanos = parse_seconds("skip-time", optarg);
      break;
    case kOptMaxEvents:
      opts->max_events = parse_positive_u64("max-events", optarg);
      break;
    case kOptMaxTime:
      opts->max_time_nanos = parse_seconds("max-time", optarg);
      break;
    case kOptSample: {
      check_once(&sample_given, "--sample*");
      double f = parse_double("sample", optarg);
      if (!(f > 0 && f <= 1)) {
        fprintf(stderr, "--sample must be in (0, 1]\n");
        exit(1);
      }
      double t = ldexp(f, 64);
      if (t < kTwoTo64) {
        opts->sample_mode = Mode::kCount;
        opts->sample_threshold = static_cast<uint64_t>(t);
      }
      break;
    }
    case kOptSampleBytes: {
      check_once(&sample_given, "--sample*");
      double period = parse_double("sample-bytes", optarg);
      if (!(period > 0)) {
        fprintf(stderr, "--sample-bytes must be positive\n");
        exit(1);
      }
      opts->sample_mode = Mode::kBytes;
      opts->sample_bytes_period = period;
      break;
    }
    case kOptSampleSeed:
      opts->sample_seed = parse_u64("sample-seed", optarg);
      break;
    case kOptFreeAtEnd:
      opts->free_at_end = true;
      break;
    case 'h':
      usage(argv[0]);
      exit(0);
    default:
      usage(argv[0]);
      exit(1);
    }
  }

  if (argc - optind != 2) {
    usage(argv[0]);
    exit(1);
  }
  return {argv[optind], argv[optind + 1]};
}

int main(int argc, char **argv) {
  Options opts;
  auto [input_name, output_name] = parse_args(argc, argv, &opts);

  int fd = open(input_name, O_RDONLY);
  if (fd < 0) {
    pabort("open");
  }

  int fd2 = open(output_name, O_WRONLY|O_CREAT|O_TRUNC, 0666);
  if (fd2 < 0) {
    pabort("open");
  }

  int rv = posix_fadvise(fd2, 0, 0, POSIX_FADV_SEQUENTIAL);
  if (rv < 0) {
    pabort("posix_fadvise");
  }
  // if our output is pipe to some decompressor, larger pipe buffer is
  // good idea
#ifdef F_SETPIPE_SZ
  fcntl(fd2, F_SETPIPE_SZ, 1 << 20);
  fcntl(fd, F_SETPIPE_SZ, 1 << 20);

  fcntl(fd2, F_SETPIPE_SZ, 16 << 20);
#endif

  signal(SIGINT, [](int dummy) {
      exit(0);
    });

  FILE* output = fdopen(fd2, "w");
  setvbuf(output, nullptr, _IOFBF, 256 << 10);
  SimpleReceiver receiver(output, opts);
  // PrintReceiver printer(&receiver);

  // ConstMapper m{mmap_mapper(fd)};
  FDInputMapper m(fd);
  // SerializeMallocEvents(&m, &printer);
  SerializeMallocEvents(&m, &receiver);

  auto& counter = receiver;

  if (opts.skip_events || opts.skip_time_nanos) {
    if (counter.skipping()) {
      fprintf(stderr, "\nwhole trace (%llu events) was skipped\n",
              (unsigned long long)counter.skipped_events);
    } else {
      fprintf(stderr, "\nskipped %llu events (%f secs of trace time); "
              "live at the end of skipped part (not in output): %zu objects, %llu bytes\n",
              (unsigned long long)counter.skipped_events,
              counter.skip_time_nanos() * 1E-9,
              counter.live_at_window_start,
              (unsigned long long)counter.live_bytes_at_window_start);
    }
  }
  if (counter.stopped()) {
    fprintf(stderr, "\nstopped early due to %s (after %llu events, at %f secs of trace time)\n",
            counter.stop_reason(),
            (unsigned long long)counter.events_seen,
            counter.trace_time_nanos() * 1E-9);
  }
  auto frac = [](uint64_t a, uint64_t b) { return b ? (double)a / b : 0.0; };
  if (opts.sample_mode != Options::SampleMode::kAll) {
    fprintf(stderr, "sampled allocations = %llu of %llu (%f); skipped events = %llu\n",
            (unsigned long long)counter.allocations_sampled,
            (unsigned long long)counter.allocations_seen,
            frac(counter.allocations_sampled, counter.allocations_seen),
            (unsigned long long)counter.unsampled_events);
    fprintf(stderr, "sampled allocation bytes = %llu of %llu (%f)\n",
            (unsigned long long)counter.allocation_bytes_sampled,
            (unsigned long long)counter.allocation_bytes_seen,
            frac(counter.allocation_bytes_sampled, counter.allocation_bytes_seen));
  }

  fprintf(stderr, "mallocs = %zu\n", counter.mallocs);
  fprintf(stderr, "frees = %zu\n", counter.frees);
  fprintf(stderr, "sized_frees = %zu\n", counter.sized_frees);
  fprintf(stderr, "reallocs = %zu\n", counter.reallocs);
  fprintf(stderr, "memaligns = %zu\n", counter.memaligns);
  fprintf(stderr, "barriers = %zu\n", counter.barriers);

  fprintf(stderr, "left allocated = %zu\n", counter.mallocs - counter.frees - counter.sized_frees + counter.memaligns);

  if (opts.free_at_end) {
    receiver.DumpAllDeallocations();
  } else {
    fprintf(stderr, "\nnot freeing objects still live at the end (see --free-at-end)\n");
  }

  fprintf(stderr, "total instructions dumped: %llu\n", (unsigned long long)counter.total_instructions_);
}
