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
  // 0 means no limit.
  uint64_t max_events{};
  // Limit on trace time (relative to the first timestamp), in
  // nanoseconds. 0 means no limit.
  uint64_t max_time_nanos{};
  // Allocations are sampled by hashing their tokens. Allocation is
  // kept if its fingerprint is below sample_threshold.
  bool sample_all{true};
  uint64_t sample_threshold{};
  uint64_t sample_seed{};
};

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
  size_t unsampled_live_{};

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

  // Input malloc events (malloc, memalign, realloc, frees) seen,
  // sampled or not.
  uint64_t events_seen{};
  uint64_t allocations_seen{};
  uint64_t allocations_sampled{};
  uint64_t unsampled_events{};

  uint64_t total_instructions_{};

  bool stopped() const { return stopped_; }
  const char* stop_reason() const { return stop_reason_; }
  uint64_t trace_time_nanos() const { return last_ts - first_ts_; }

private:
  bool IsSampled(uint64_t tok) const {
    return opts_.sample_all || mix64(tok ^ seed_mix_) < opts_.sample_threshold;
  }

  // Called at the start of every malloc event. Returns false if the
  // event should be ignored because we hit one of the limits.
  bool Admit() {
    if (stopped_) {
      return false;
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
  }
  if (opts_.max_time_nanos && ts > first_ts_
      && ts - first_ts_ > opts_.max_time_nanos) {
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

void SimpleReceiver::Malloc(uint64_t tok, uint64_t size) {
  if (!Admit()) {
    return;
  }
  allocations_seen++;
  if (!IsSampled(tok)) {
    allocated_.Insert(tok, kUnsampledReg, size);
    unsampled_live_++;
    unsampled_events++;
    return;
  }
  allocations_sampled++;

  auto reg = ids_space_.allocate_id();
  allocated_.Insert(tok, reg, size);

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
  allocations_seen++;
  if (!IsSampled(tok)) {
    allocated_.Insert(tok, kUnsampledReg, size);
    unsampled_live_++;
    unsampled_events++;
    return;
  }
  allocations_sampled++;

  auto reg = ids_space_.allocate_id();
  allocated_.Insert(tok, reg, size);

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
  allocated_.Erase(e);

  // Note, realloc-ed chunk inherits sampling decision of the original
  // allocation. So chains of reallocs are either fully in or out.
  if (old_reg == kUnsampledReg) {
    allocated_.Insert(new_tok, kUnsampledReg, new_size);
    unsampled_events++;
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
    unsampled_events++;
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
    unsampled_events++;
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
          "  --max-events=N      stop after first N malloc events (mallocs,\n"
          "                      memaligns, reallocs and frees, counted\n"
          "                      before sampling)\n"
          "  --max-time=SECONDS  stop at given trace time (relative to the\n"
          "                      first timestamp); fractions are ok\n"
          "  --sample=FRACTION   keep only given fraction (0..1] of\n"
          "                      allocations, chosen by hashing their tokens;\n"
          "                      reallocs inherit original's decision\n"
          "  --sample-seed=N     seed for sampling hash (default 0)\n"
          "  -h, --help          show this help\n"
          "\n"
          "Objects still live at the end (or when limit is hit) are freed\n"
          "at the end of instructions stream.\n",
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

// Returns input and output file names.
static std::pair<const char*, const char*> parse_args(int argc, char** argv,
                                                      Options* opts) {
  enum { kOptMaxEvents = 256, kOptMaxTime, kOptSample, kOptSampleSeed };
  static const struct option long_options[] = {
    {"max-events", required_argument, nullptr, kOptMaxEvents},
    {"max-time", required_argument, nullptr, kOptMaxTime},
    {"sample", required_argument, nullptr, kOptSample},
    {"sample-seed", required_argument, nullptr, kOptSampleSeed},
    {"help", no_argument, nullptr, 'h'},
    {nullptr, 0, nullptr, 0},
  };

  int opt;
  while ((opt = getopt_long(argc, argv, "h", long_options, nullptr)) != -1) {
    switch (opt) {
    case kOptMaxEvents:
      opts->max_events = parse_u64("max-events", optarg);
      if (opts->max_events == 0) {
        fprintf(stderr, "--max-events must be positive\n");
        exit(1);
      }
      break;
    case kOptMaxTime: {
      double secs = parse_double("max-time", optarg);
      if (!(secs > 0) || secs * 1E9 >= 18446744073709551616.0) {
        fprintf(stderr, "--max-time must be positive (and sane)\n");
        exit(1);
      }
      opts->max_time_nanos = static_cast<uint64_t>(secs * 1E9);
      if (opts->max_time_nanos == 0) {
        opts->max_time_nanos = 1;
      }
      break;
    }
    case kOptSample: {
      double f = parse_double("sample", optarg);
      if (!(f > 0 && f <= 1)) {
        fprintf(stderr, "--sample must be in (0, 1]\n");
        exit(1);
      }
      double t = ldexp(f, 64);
      if (t >= 18446744073709551616.0) {
        opts->sample_all = true;
      } else {
        opts->sample_all = false;
        opts->sample_threshold = static_cast<uint64_t>(t);
      }
      break;
    }
    case kOptSampleSeed:
      opts->sample_seed = parse_u64("sample-seed", optarg);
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

  if (counter.stopped()) {
    fprintf(stderr, "\nstopped early due to %s (after %llu events, at %f secs of trace time)\n",
            counter.stop_reason(),
            (unsigned long long)counter.events_seen,
            counter.trace_time_nanos() * 1E-9);
  }
  if (!opts.sample_all) {
    fprintf(stderr, "sampled allocations = %llu of %llu (%f); skipped events = %llu\n",
            (unsigned long long)counter.allocations_sampled,
            (unsigned long long)counter.allocations_seen,
            counter.allocations_seen
            ? (double)counter.allocations_sampled / counter.allocations_seen : 0.0,
            (unsigned long long)counter.unsampled_events);
  }

  fprintf(stderr, "mallocs = %zu\n", counter.mallocs);
  fprintf(stderr, "frees = %zu\n", counter.frees);
  fprintf(stderr, "sized_frees = %zu\n", counter.sized_frees);
  fprintf(stderr, "reallocs = %zu\n", counter.reallocs);
  fprintf(stderr, "memaligns = %zu\n", counter.memaligns);
  fprintf(stderr, "barriers = %zu\n", counter.barriers);

  fprintf(stderr, "left allocated = %zu\n", counter.mallocs - counter.frees - counter.sized_frees + counter.memaligns);

  receiver.DumpAllDeallocations();

  fprintf(stderr, "total instructions dumped: %llu\n", (unsigned long long)counter.total_instructions_);
}
