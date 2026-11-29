// -*- Mode: C++; c-basic-offset: 2; indent-tabs-mode: nil -*-
//
// Quick overall assessment of the workload in postprocessed trace
// (i.e. instructions, as consumed by replay): counts, rates,
// distributions of request sizes and of object lifetimes, live heap
// over time, cross-thread frees etc.
//
// Lifetimes are measured both in time and in "allocations clock"
// (number of allocations made between object's allocation and its
// free). Note, trace timestamps are coarse (they're updated once per
// chunk of thread's events), so the latter is more precise for short
// lived objects.
//
// Realloc is counted as free of the old chunk and allocation of the
// new one. All sizes are requested sizes (i.e. without allocator's
// rounding or overheads).
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/instruction.h"

namespace {

// Log-linear histogram: 4 sub-buckets per power of 2 (so values are
// known within 25%), values below 4 are exact.
struct Hist {
  static constexpr int kBuckets = 256;
  uint64_t cnt[kBuckets]{};
  uint64_t wt[kBuckets]{};
  uint64_t n{};
  uint64_t w{};
  uint64_t max{};

  static int bucket(uint64_t v) {
    if (v < 4) {
      return v;
    }
    int e = 63 - __builtin_clzll(v);
    return 4 * (e - 1) + ((v >> (e - 2)) & 3);
  }
  static uint64_t lower(int i) {
    if (i < 4) {
      return i;
    }
    int e = i / 4 + 1;
    return uint64_t(4 + i % 4) << (e - 2);
  }
  // "Octave" of value: 0 for 0, k for [2^(k-1), 2^k).
  static int octave(uint64_t v) {
    return v == 0 ? 0 : 64 - __builtin_clzll(v);
  }

  void add(uint64_t v, uint64_t weight) {
    int b = bucket(v);
    cnt[b]++;
    wt[b] += weight;
    n++;
    w += weight;
    max = std::max(max, v);
  }

  void merge(const Hist& o) {
    for (int i = 0; i < kBuckets; i++) {
      cnt[i] += o.cnt[i];
      wt[i] += o.wt[i];
    }
    n += o.n;
    w += o.w;
    max = std::max(max, o.max);
  }

  // Approximate (lower bound of bucket) value below which q fraction
  // of count (or weight) lies.
  uint64_t percentile(double q, bool by_weight) const {
    const uint64_t* a = by_weight ? wt : cnt;
    double total = by_weight ? w : n;
    if (total == 0) {
      return 0;
    }
    double target = q * total;
    double cum = 0;
    for (int i = 0; i < kBuckets; i++) {
      cum += a[i];
      if (cum >= target && a[i] != 0) {
        return std::min(lower(i), max);
      }
    }
    return max;
  }
};

std::string fmt_bytes(double v) {
  static const char* units[] = {"", "K", "M", "G", "T", "P"};
  int u = 0;
  while (v >= 1024 && u < 5) {
    v /= 1024;
    u++;
  }
  char buf[32];
  if (u == 0 || v >= 100 || v == (uint64_t)v) {
    snprintf(buf, sizeof(buf), "%.0f%s", v, units[u]);
  } else {
    snprintf(buf, sizeof(buf), "%.1f%s", v, units[u]);
  }
  return buf;
}

// Like fmt_bytes, for counts which are bucketed by powers of 2.
std::string fmt_pow2(double v) {
  return fmt_bytes(v);
}

std::string fmt_count(double v) {
  static const char* units[] = {"", "k", "M", "G", "T"};
  int u = 0;
  while (v >= 1000 && u < 4) {
    v /= 1000;
    u++;
  }
  char buf[32];
  if (u == 0 || v >= 100) {
    snprintf(buf, sizeof(buf), "%.0f%s", v, units[u]);
  } else {
    snprintf(buf, sizeof(buf), "%.1f%s", v, units[u]);
  }
  return buf;
}

std::string fmt_nanos(double ns) {
  char buf[32];
  if (ns < 1E3) {
    snprintf(buf, sizeof(buf), "%.0fns", ns);
  } else if (ns < 1E6) {
    snprintf(buf, sizeof(buf), "%.3gus", ns / 1E3);
  } else if (ns < 1E9) {
    snprintf(buf, sizeof(buf), "%.3gms", ns / 1E6);
  } else {
    snprintf(buf, sizeof(buf), "%.4gs", ns / 1E9);
  }
  return buf;
}

double pct(double a, double b) {
  return b ? 100.0 * a / b : 0.0;
}

typedef std::string (*Formatter)(double);

// Prints per-octave table, percentiles by count and by weight.
void print_hist(const Hist& h, Formatter fmt, const char* weight_name) {
  if (h.n == 0) {
    printf("  (empty)\n");
    return;
  }
  printf("  percentiles by count:  ");
  static const double qs[] = {0.5, 0.9, 0.99, 0.999};
  static const char* qn[] = {"p50", "p90", "p99", "p99.9"};
  for (int i = 0; i < 4; i++) {
    printf(" %s~%s", qn[i], fmt(h.percentile(qs[i], false)).c_str());
  }
  printf(" max=%s\n", fmt(h.max).c_str());
  printf("  percentiles by %s:", weight_name);
  for (int i = 0; i < 4; i++) {
    printf(" %s~%s", qn[i], fmt(h.percentile(qs[i], true)).c_str());
  }
  printf("\n\n");

  uint64_t ocnt[65]{};
  uint64_t owt[65]{};
  for (int i = 0; i < Hist::kBuckets; i++) {
    int o = Hist::octave(Hist::lower(i));
    ocnt[o] += h.cnt[i];
    owt[o] += h.wt[i];
  }
  int first = 0;
  while (ocnt[first] == 0) {
    first++;
  }
  int last = 64;
  while (ocnt[last] == 0) {
    last--;
  }
  uint64_t max_cnt = *std::max_element(ocnt, ocnt + 65);

  printf("  %-18s %8s %6s %6s %8s %6s %6s\n",
         "range", "count", "%", "cum%", weight_name, "%", "cum%");
  uint64_t cum_cnt = 0;
  uint64_t cum_wt = 0;
  bool skipped = false;
  for (int o = first; o <= last; o++) {
    cum_cnt += ocnt[o];
    cum_wt += owt[o];
    if (ocnt[o] == 0) {
      if (!skipped) {
        printf("  %-18s\n", "...");
      }
      skipped = true;
      continue;
    }
    skipped = false;
    std::string range;
    if (o == 0) {
      range = fmt(0);
    } else if (o == 1) {
      range = fmt(1);
    } else {
      range = "[" + fmt(uint64_t{1} << (o - 1)) + ", "
        + (o == 64 ? std::string("inf") : fmt(double(uint64_t{1} << o))) + ")";
    }
    int bar = (int)((30 * ocnt[o] + max_cnt - 1) / max_cnt);
    printf("  %-18s %8s %6.2f %6.2f %8s %6.2f %6.2f %s\n",
           range.c_str(), fmt_count(ocnt[o]).c_str(),
           pct(ocnt[o], h.n), pct(cum_cnt, h.n),
           fmt_bytes(owt[o]).c_str(),
           pct(owt[o], h.w), pct(cum_wt, h.w),
           std::string(bar, '#').c_str());
  }
}

struct Obj {
  uint64_t size;
  uint64_t seq;  // number of allocations made before this one
  uint64_t ts;
  uint32_t thread;
  uint32_t live;
};

struct FreeStats {
  Hist lifetime_allocs;
  Hist lifetime_nanos;
  uint64_t cross_thread{};

  void merge(const FreeStats& o) {
    lifetime_allocs.merge(o.lifetime_allocs);
    lifetime_nanos.merge(o.lifetime_nanos);
    cross_thread += o.cross_thread;
  }
};

struct Snapshot {
  uint64_t ts;
  uint64_t seq;
  uint64_t live_objs;
  uint64_t live_bytes;
};

class Stats {
public:
  void Process(const Instruction& i);
  void Finish();
  void Print(int top_n, int timeline_rows);

private:
  void Alloc(uint64_t reg, uint64_t size);
  void Free(uint64_t reg, bool at_end_candidate);
  void MaybeMergePending();
  Snapshot Snap() const {
    return Snapshot{cur_ts_, seq_, live_objs_, live_bytes_};
  }

  std::vector<Obj> objs_;

  uint64_t instructions_{};
  uint64_t type_counts_[8]{};
  uint64_t bad_instructions_{};

  bool have_ts_{};
  uint64_t first_ts_{};
  uint64_t cur_ts_{};
  uint64_t ts_updates_{};
  std::unordered_set<uint64_t> cpus_;

  std::unordered_map<uint64_t, uint32_t> thread_index_;
  std::vector<bool> thread_alive_;
  uint32_t cur_thread_{};
  uint64_t live_threads_{};
  uint64_t max_live_threads_{};

  uint64_t seq_{};
  uint64_t live_objs_{};
  uint64_t live_bytes_{};
  uint64_t peak_objs_{};
  uint64_t peak_bytes_{};
  uint64_t peak_bytes_ts_{};

  Hist sizes_;
  static constexpr uint64_t kSmallSizes = 1 << 16;
  std::vector<uint64_t> small_size_counts_ = std::vector<uint64_t>(kSmallSizes);
  std::unordered_map<uint64_t, uint64_t> large_size_counts_;
  std::unordered_map<uint64_t, uint64_t> alignments_;

  uint64_t realloc_grow_{};
  uint64_t realloc_shrink_{};
  uint64_t realloc_same_{};

  FreeStats frees_;
  // Plain FREE instructions are what postprocess emits at the end of
  // trace for objects which are still live (with --free-at-end). So we accumulate runs of
  // them here, and merge into frees_ only if some other malloc
  // instruction follows. What remains at the end is objects live at
  // the end of trace.
  FreeStats pending_;
  Snapshot before_pending_{};

  // Snapshot is taken every timeline_period_ instructions. When we
  // have too many, we drop every other one and double the period.
  static constexpr size_t kMaxTimeline = 4096;
  std::vector<Snapshot> timeline_;
  uint64_t timeline_period_{256};
  Snapshot final_{};
};

void Stats::MaybeMergePending() {
  if (pending_.lifetime_allocs.n != 0) {
    frees_.merge(pending_);
    pending_ = FreeStats{};
  }
}

void Stats::Alloc(uint64_t reg, uint64_t size) {
  if (reg >= objs_.size()) {
    objs_.resize(std::max<size_t>(reg + 1, objs_.size() * 2));
  }
  Obj& o = objs_[reg];
  if (o.live) {
    bad_instructions_++;
    live_objs_--;
    live_bytes_ -= o.size;
  }
  o.size = size;
  o.seq = seq_++;
  o.ts = cur_ts_;
  o.thread = cur_thread_;
  o.live = 1;

  live_objs_++;
  live_bytes_ += size;
  peak_objs_ = std::max(peak_objs_, live_objs_);
  if (live_bytes_ > peak_bytes_) {
    peak_bytes_ = live_bytes_;
    peak_bytes_ts_ = cur_ts_;
  }

  sizes_.add(size, size);
  if (size < kSmallSizes) {
    small_size_counts_[size]++;
  } else {
    large_size_counts_[size]++;
  }
}

void Stats::Free(uint64_t reg, bool at_end_candidate) {
  if (reg >= objs_.size() || !objs_[reg].live) {
    bad_instructions_++;
    return;
  }
  Obj& o = objs_[reg];
  o.live = 0;
  live_objs_--;
  live_bytes_ -= o.size;

  FreeStats* fs = at_end_candidate ? &pending_ : &frees_;
  // Note, o.seq is number of allocations before o's.
  fs->lifetime_allocs.add(seq_ - o.seq - 1, o.size);
  fs->lifetime_nanos.add(cur_ts_ > o.ts ? cur_ts_ - o.ts : 0, o.size);
  fs->cross_thread += (o.thread != cur_thread_);
}

void Stats::Process(const Instruction& i) {
  instructions_++;
  if (i.type >= 8) {
    bad_instructions_++;
    return;
  }
  type_counts_[i.type]++;

  switch (i.type) {
  case Instruction::Type::MALLOC:
    MaybeMergePending();
    Alloc(i.reg, i.malloc.size);
    break;
  case Instruction::Type::MEMALIGN:
    MaybeMergePending();
    Alloc(i.reg, i.malloc.size);
    alignments_[i.malloc.align]++;
    break;
  case Instruction::Type::REALLOC: {
    MaybeMergePending();
    uint64_t old_size = i.reg < objs_.size() ? objs_[i.reg].size : 0;
    if (i.realloc.new_size > old_size) {
      realloc_grow_++;
    } else if (i.realloc.new_size < old_size) {
      realloc_shrink_++;
    } else {
      realloc_same_++;
    }
    Free(i.reg, false);
    Alloc(i.realloc.new_reg, i.realloc.new_size);
    break;
  }
  case Instruction::Type::FREE_SIZED:
    MaybeMergePending();
    Free(i.reg, false);
    break;
  case Instruction::Type::FREE:
    if (pending_.lifetime_allocs.n == 0) {
      before_pending_ = Snap();
    }
    Free(i.reg, true);
    break;
  case Instruction::Type::SWITCH_THREAD: {
    auto [it, inserted] = thread_index_.emplace(i.switch_thread.thread_id,
                                                thread_index_.size());
    cur_thread_ = it->second;
    if (inserted) {
      thread_alive_.push_back(false);
    }
    if (!thread_alive_[cur_thread_]) {
      thread_alive_[cur_thread_] = true;
      live_threads_++;
      max_live_threads_ = std::max(max_live_threads_, live_threads_);
    }
    break;
  }
  case Instruction::Type::KILL_THREAD:
    if (!thread_index_.empty() && thread_alive_[cur_thread_]) {
      thread_alive_[cur_thread_] = false;
      live_threads_--;
    }
    break;
  case Instruction::Type::SET_TS_CPU:
    if (!have_ts_) {
      have_ts_ = true;
      first_ts_ = i.ts_cpu.ts;
    }
    cur_ts_ = i.ts_cpu.ts;
    ts_updates_++;
    cpus_.insert(i.ts_cpu.cpu);
    break;
  }

  if ((instructions_ & (timeline_period_ - 1)) == 0
      && pending_.lifetime_allocs.n == 0) {
    if (timeline_.size() >= kMaxTimeline) {
      for (size_t k = 0; k < kMaxTimeline / 2; k++) {
        timeline_[k] = timeline_[2 * k + 1];
      }
      timeline_.resize(kMaxTimeline / 2);
      timeline_period_ *= 2;
    }
    if ((instructions_ & (timeline_period_ - 1)) == 0) {
      timeline_.push_back(Snap());
    }
  }
}

void Stats::Finish() {
  final_ = pending_.lifetime_allocs.n != 0 ? before_pending_ : Snap();
  timeline_.push_back(final_);
}

void Stats::Print(int top_n, int timeline_rows) {
  using T = Instruction::Type;
  uint64_t allocs = type_counts_[T::MALLOC] + type_counts_[T::MEMALIGN]
    + type_counts_[T::REALLOC];
  uint64_t end_ts = final_.ts;
  double secs = have_ts_ ? (end_ts - first_ts_) * 1E-9 : 0;

  printf("== Overview\n");
  printf("instructions: %" PRIu64 "\n", instructions_);
  printf("  malloc %" PRIu64 ", memalign %" PRIu64 ", realloc %" PRIu64
         ", free %" PRIu64 ", free at end %" PRIu64 "\n",
         type_counts_[T::MALLOC], type_counts_[T::MEMALIGN],
         type_counts_[T::REALLOC],
         type_counts_[T::FREE_SIZED] + type_counts_[T::FREE]
         - pending_.lifetime_allocs.n,
         pending_.lifetime_allocs.n);
  printf("  thread switches %" PRIu64 ", thread kills %" PRIu64
         ", timestamp updates %" PRIu64 " (every ~%.0f malloc ops)\n",
         type_counts_[T::SWITCH_THREAD], type_counts_[T::KILL_THREAD],
         ts_updates_,
         ts_updates_ ? double(instructions_ - type_counts_[T::SWITCH_THREAD]
                              - type_counts_[T::KILL_THREAD] - ts_updates_)
         / ts_updates_ : 0.0);
  if (bad_instructions_) {
    printf("  WARNING: %" PRIu64 " inconsistent instructions (bad type, free of"
           " non-live register, malloc into live register)\n", bad_instructions_);
  }
  printf("trace time: %.6f s\n", secs);
  printf("threads: %zu seen, max %" PRIu64 " live at once; cpus: %zu\n",
         thread_index_.size(), max_live_threads_, cpus_.size());
  printf("allocations: %" PRIu64 ", %s bytes (avg %.1f bytes)\n",
         allocs, fmt_bytes(sizes_.w).c_str(),
         allocs ? double(sizes_.w) / allocs : 0.0);
  if (secs > 0) {
    printf("rate: %s allocs/sec, %s bytes/sec\n",
           fmt_count(allocs / secs).c_str(),
           fmt_bytes(sizes_.w / secs).c_str());
  }
  printf("peak live: %s objects, %s bytes (at %.6f s)\n",
         fmt_count(peak_objs_).c_str(), fmt_bytes(peak_bytes_).c_str(),
         have_ts_ ? (peak_bytes_ts_ - first_ts_) * 1E-9 : 0.0);
  printf("live at end: %s objects, %s bytes\n",
         fmt_count(final_.live_objs).c_str(),
         fmt_bytes(final_.live_bytes).c_str());
  printf("cross-thread frees: %" PRIu64 " of %" PRIu64 " (%.2f%%)\n",
         frees_.cross_thread, frees_.lifetime_allocs.n,
         pct(frees_.cross_thread, frees_.lifetime_allocs.n));
  if (type_counts_[T::REALLOC]) {
    printf("reallocs: grow %" PRIu64 ", shrink %" PRIu64 ", same size %" PRIu64 "\n",
           realloc_grow_, realloc_shrink_, realloc_same_);
  }
  if (!alignments_.empty()) {
    std::vector<std::pair<uint64_t, uint64_t>> v(alignments_.begin(), alignments_.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
    printf("memalign alignments:");
    for (size_t k = 0; k < v.size() && k < 8; k++) {
      printf(" %s (%.1f%%)", fmt_bytes(v[k].first).c_str(),
             pct(v[k].second, type_counts_[T::MEMALIGN]));
    }
    printf("\n");
  }

  printf("\n== Request sizes (malloc, memalign, realloc)\n");
  print_hist(sizes_, fmt_bytes, "bytes");

  std::vector<std::pair<uint64_t, uint64_t>> top;
  for (uint64_t s = 0; s < kSmallSizes; s++) {
    if (small_size_counts_[s]) {
      top.emplace_back(s, small_size_counts_[s]);
    }
  }
  top.insert(top.end(), large_size_counts_.begin(), large_size_counts_.end());
  size_t distinct = top.size();
  size_t n = std::min<size_t>(top_n, top.size());
  std::partial_sort(top.begin(), top.begin() + n, top.end(),
                    [](auto& a, auto& b) { return a.second > b.second; });
  printf("\n  distinct sizes: %zu; top %zu by count:\n", distinct, n);
  uint64_t cum = 0;
  for (size_t k = 0; k < n; k++) {
    cum += top[k].second;
    printf("  %12" PRIu64 " bytes: %8s %6.2f%% (cum %6.2f%%)\n",
           top[k].first, fmt_count(top[k].second).c_str(),
           pct(top[k].second, sizes_.n), pct(cum, sizes_.n));
  }

  printf("\n== Lifetimes in allocations (number of allocations made"
         " meanwhile; excludes objects live at end)\n");
  print_hist(frees_.lifetime_allocs, fmt_pow2, "bytes");

  printf("\n== Lifetimes in time (excludes objects live at end; note,"
         " timestamps are coarse)\n");
  print_hist(frees_.lifetime_nanos, fmt_nanos, "bytes");

  printf("\n== Live heap over time (requested bytes; peak is %s)\n",
         fmt_bytes(peak_bytes_).c_str());
  printf("  %12s %10s %10s %10s\n", "time, s", "allocs", "objects", "bytes");
  size_t rows = std::min<size_t>(timeline_rows, timeline_.size());
  for (size_t r = 0; r < rows; r++) {
    size_t idx = rows == 1 ? timeline_.size() - 1
      : r * (timeline_.size() - 1) / (rows - 1);
    const Snapshot& s = timeline_[idx];
    printf("  %12.6f %10s %10s %10s\n",
           have_ts_ ? (s.ts - first_ts_) * 1E-9 : 0.0,
           fmt_count(s.seq).c_str(), fmt_count(s.live_objs).c_str(),
           fmt_bytes(s.live_bytes).c_str());
  }
}

void usage(const char* argv0) {
  fprintf(stderr,
          "Usage: %s [options] [instructions-file]\n"
          "\n"
          "Prints overall stats of the workload in postprocessed trace\n"
          "(read from given file or stdin): sizes, lifetimes, live heap etc.\n"
          "\n"
          "Options:\n"
          "  --top=N        show N most frequent sizes (default 10)\n"
          "  --timeline=N   show N rows of live heap over time (default 20)\n"
          "  -h, --help     show this help\n",
          argv0);
}

int parse_int(const char* opt, const char* arg) {
  char* end;
  errno = 0;
  long v = strtol(arg, &end, 10);
  if (errno != 0 || end == arg || *end != '\0' || v < 1 || v > 1000000) {
    fprintf(stderr, "bad --%s value: %s\n", opt, arg);
    exit(1);
  }
  return v;
}

}  // namespace

int main(int argc, char** argv) {
  int top_n = 10;
  int timeline_rows = 20;

  enum { kOptTop = 256, kOptTimeline };
  static const struct option long_options[] = {
    {"top", required_argument, nullptr, kOptTop},
    {"timeline", required_argument, nullptr, kOptTimeline},
    {"help", no_argument, nullptr, 'h'},
    {nullptr, 0, nullptr, 0},
  };
  int opt;
  while ((opt = getopt_long(argc, argv, "h", long_options, nullptr)) != -1) {
    switch (opt) {
    case kOptTop:
      top_n = parse_int("top", optarg);
      break;
    case kOptTimeline:
      timeline_rows = parse_int("timeline", optarg);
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

  int fd = 0;
  if (optind < argc) {
    fd = open(argv[optind], O_RDONLY);
    if (fd < 0) {
      perror("open");
      exit(1);
    }
  }
#ifdef F_SETPIPE_SZ
  fcntl(fd, F_SETPIPE_SZ, 1 << 20);
  fcntl(fd, F_SETPIPE_SZ, 16 << 20);
#endif

  static Stats stats;

  constexpr size_t kBufInstructions = 1 << 16;
  std::vector<char> buf(kBufInstructions * sizeof(Instruction));
  size_t have = 0;
  for (;;) {
    ssize_t rv = read(fd, buf.data() + have, buf.size() - have);
    if (rv < 0) {
      if (errno == EINTR) {
        continue;
      }
      perror("read");
      exit(1);
    }
    if (rv == 0) {
      break;
    }
    have += rv;
    size_t n = have / sizeof(Instruction);
    for (size_t k = 0; k < n; k++) {
      Instruction i(0);
      memcpy(&i, buf.data() + k * sizeof(Instruction), sizeof(Instruction));
      stats.Process(i);
    }
    size_t used = n * sizeof(Instruction);
    memmove(buf.data(), buf.data() + used, have - used);
    have -= used;
  }
  if (have != 0) {
    fprintf(stderr, "WARNING: %zu trailing bytes (truncated instruction)\n", have);
  }

  stats.Finish();
  stats.Print(top_n, timeline_rows);
  return 0;
}
