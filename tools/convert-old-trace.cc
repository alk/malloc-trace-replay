// -*- Mode: C++; c-basic-offset: 2; indent-tabs-mode: nil -*-
//
// One-off converter: pre-magic malloc traces (format as of git tag T,
// i.e. the 2018 wip-malloc-tracing era) -> current trace format.
//
// Differences handled:
//
//  * Current format starts with 4 byte magic, old doesn't. We prepend
//    it (and refuse input that already has it).
//
//  * Old sized free had 2nd word: zigzag(size - prev_size). That
//    prev_size is the same per-thread state that malloc, realloc and
//    memalign size deltas are relative to. Current sized free has no
//    size word. So we drop it, but since the size state is no longer
//    advanced by sized frees, all following malloc/realloc/memalign
//    deltas have to be re-based. This changes encoded lengths, so
//    Buf events (which carry their payload size) are rewritten
//    too.
//
//  * Varint encoding of huge values (>= 2^53) differs. Old: 10 byte
//    form; new: 9 byte form (>= 2^56) with 8 byte form covering
//    everything below. We decode old and encode new.
//
// Streams stdin -> stdout (traces are huge), e.g.:
//
//   g++ -O2 -std=c++17 -o convert-old-trace tools/convert-old-trace.cc
//   zcat .git/muppet-trace-2.gz | ./convert-old-trace | lz4 > new-trace.lz4
//
// The input is checked strictly: buffers must contain only per-thread
// events and exactly match their declared size, and only Buf, Death,
// SyncBarrier and End may appear between buffers (just like old
// decoders required). Any violation means the input is damaged and is
// a fatal error, unless --salvage is given. With --salvage the output
// stops at the last buffer before the first violation (no End event is
// written; same as for traces that were simply cut short), with a loud
// warning.
//
// Not part of the regular build on purpose.

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <string>
#include <unordered_map>
#include <vector>

namespace {

constexpr uint32_t kMagic = 0x6CBD63E4;

constexpr unsigned kEventMalloc = 0x00;
constexpr unsigned kEventFree = 0x01;
constexpr unsigned kEventTok = 0x02;
constexpr unsigned kEventBuf = 0x03;
constexpr unsigned kEventFreeSized = 0x04;
constexpr unsigned kEventDeath = 0x07;
constexpr unsigned kEventEnd = 0x0f;
constexpr unsigned kEventRealloc = 0x17;
constexpr unsigned kEventMemalign = 0x1f;
constexpr unsigned kEventSyncBarrier = 0x27;

constexpr unsigned kTypeShift = 3;
constexpr unsigned kExtTypeShift = 8;

[[noreturn]] void die(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void die(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  fprintf(stderr, "convert-old-trace: ");
  vfprintf(stderr, fmt, ap);
  fprintf(stderr, "\n");
  va_end(ap);
  exit(1);
}

// Thrown when input ends in the middle of an event.
struct Truncated {};

// Thrown when input is structurally inconsistent.
struct Corrupt {
  std::string msg;
};

[[noreturn]] void corrupt(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void corrupt(const char* fmt, ...) {
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  throw Corrupt{buf};
}

uint64_t zigzag(int64_t v) { return (static_cast<uint64_t>(v) << 1) ^ static_cast<uint64_t>(v >> 63); }
int64_t unzigzag(uint64_t v) { return static_cast<int64_t>(v >> 1) ^ -static_cast<int64_t>(v & 1); }

unsigned decode_type(uint64_t first_word) {
  unsigned t = first_word & 7;
  return t != 7 ? t : (first_word & 0xff);
}

// ---------------------------------------------------------------------
// Input sources. get() returns byte or -1 on EOF.

class FileSrc {
 public:
  explicit FileSrc(FILE* f) : f_(f), buf_(1 << 20) { fill(); }

  int get() {
    if (pos_ == len_ && !fill()) {
      return -1;
    }
    return buf_[pos_++];
  }

  // First (up to) n bytes without consuming them. Returns count.
  size_t peek(uint8_t* out, size_t n) {
    // buffer is always refilled in full, so at start it has all we need
    // unless input is tiny.
    size_t avail = len_ - pos_;
    if (avail > n) avail = n;
    memcpy(out, buf_.data() + pos_, avail);
    return avail;
  }

  void read_exact(std::vector<uint8_t>* out, size_t n) {
    out->resize(n);
    size_t done = 0;
    while (done < n) {
      if (pos_ == len_ && !fill()) {
        throw Truncated{};
      }
      size_t chunk = len_ - pos_;
      if (chunk > n - done) chunk = n - done;
      memcpy(out->data() + done, buf_.data() + pos_, chunk);
      pos_ += chunk;
      done += chunk;
    }
  }

  bool at_eof() { return pos_ == len_ && !fill(); }

  // Offset in the input stream of the next byte to be read.
  uint64_t offset() const { return consumed_ + pos_; }

 private:
  bool fill() {
    consumed_ += len_;
    len_ = fread(buf_.data(), 1, buf_.size(), f_);
    pos_ = 0;
    if (len_ == 0 && ferror(f_)) {
      die("read error");
    }
    return len_ != 0;
  }

  FILE* f_;
  std::vector<uint8_t> buf_;
  size_t pos_ = 0;
  size_t len_ = 0;
  uint64_t consumed_ = 0;
};

class MemSrc {
 public:
  explicit MemSrc(const std::vector<uint8_t>& v) : base_(v.data()), p_(v.data()), end_(v.data() + v.size()) {}
  int get() { return p_ == end_ ? -1 : *p_++; }
  size_t offset() const { return p_ - base_; }

 private:
  const uint8_t* base_;
  const uint8_t* p_;
  const uint8_t* end_;
};

// ---------------------------------------------------------------------
// Varints.

// Decodes OLD varint format. Returns false on clean EOF (no bytes at
// all), throws Truncated if EOF comes mid-value.
template <typename S>
bool read_varint(S& s, uint64_t* out) {
  int b0 = s.get();
  if (b0 < 0) {
    return false;
  }
  if (b0 & 1) {
    *out = static_cast<unsigned>(b0) >> 1;
    return true;
  }
  auto next = [&]() -> uint64_t {
    int b = s.get();
    if (b < 0) throw Truncated{};
    return static_cast<uint64_t>(b);
  };
  if (b0 != 0) {
    // n bytes where n-1 is number of trailing zeros of first byte;
    // value is the n bytes (little endian) shifted right by n.
    unsigned n = __builtin_ctz(b0) + 1;  // 2..8
    uint64_t w = b0;
    for (unsigned i = 1; i < n; i++) {
      w |= next() << (8 * i);
    }
    *out = w >> n;
    return true;
  }
  // First byte is 0: only the old 10 byte form is possible. Low 10
  // bits are 0b1000000000, then low 54 bits of value, then 16 bits with
  // the remaining high bits.
  uint64_t low = 0;
  for (unsigned i = 1; i < 8; i++) {
    low |= next() << (8 * i);
  }
  uint64_t high = next();
  high |= next() << 8;
  if ((low & 0x3ff) != 0x200) {
    corrupt("unexpected varint form (first byte is 0, but not old 10 byte form)");
  }
  *out = (low >> 10) | (high << 54);
  return true;
}

// Encodes CURRENT varint format (AltVarintCodec).
void put_varint(std::vector<uint8_t>* out, uint64_t v) {
  if (v >> 56) {
    out->push_back(0);
    for (int i = 0; i < 8; i++) {
      out->push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
    return;
  }
  unsigned n = 1;
  while (n < 8 && v >= (1ULL << (7 * n))) {
    n++;
  }
  uint64_t w = ((v << 1) | 1) << (n - 1);
  for (unsigned i = 0; i < n; i++) {
    out->push_back(static_cast<uint8_t>(w >> (8 * i)));
  }
}

// ---------------------------------------------------------------------

struct ThreadState {
  // size is encoded as delta to previous size, in old format "previous"
  // included sized frees. In new one it doesn't.
  uint64_t old_prev_size = 0;
  uint64_t new_prev_size = 0;
};

struct Stats {
  uint64_t bufs, mallocs, frees, sized_frees, reallocs, memaligns, toks, deaths, barriers;
  uint64_t bytes_in, bytes_out;
};
Stats stats;

// Converts one Buf payload (stream of per-thread events). Throws
// Corrupt if payload isn't exactly a sequence of valid events.
void convert_payload(const std::vector<uint8_t>& in, ThreadState* st, std::vector<uint8_t>* out) {
  MemSrc s(in);

  auto must = [&]() -> uint64_t {
    uint64_t w;
    bool ok;
    try {
      ok = read_varint(s, &w);
    } catch (Truncated&) {
      ok = false;
    }
    if (!ok) corrupt("buffer ends in the middle of an event (at payload offset %zu)", s.offset());
    return w;
  };

  // Rebases size delta in `word` (whose delta is stored above `shift`
  // bits) and emits updated version, with `type` as event type part.
  auto rebase_size = [&](uint64_t word, unsigned shift, unsigned type) {
    st->old_prev_size += unzigzag(word >> shift);
    uint64_t sz = st->old_prev_size;
    uint64_t z = zigzag(static_cast<int64_t>(sz - st->new_prev_size));
    st->new_prev_size = sz;
    if ((z << shift) >> shift != z) corrupt("size delta too large to encode");
    return (z << shift) | type;
  };

  for (;;) {
    uint64_t w1;
    bool ok;
    try {
      ok = read_varint(s, &w1);
    } catch (Truncated&) {
      corrupt("buffer ends in the middle of an event (at payload offset %zu)", s.offset());
    }
    if (!ok) break;

    switch (decode_type(w1)) {
      case kEventMalloc:
        stats.mallocs++;
        put_varint(out, rebase_size(w1, kTypeShift, kEventMalloc));
        break;
      case kEventFree:
        stats.frees++;
        put_varint(out, w1);
        break;
      case kEventTok: {
        stats.toks++;
        uint64_t w2 = must();
        put_varint(out, w1);
        put_varint(out, w2);
        break;
      }
      case kEventFreeSized: {
        stats.sized_frees++;
        uint64_t w2 = must();
        // The only thing the size word was good for in new format is
        // moving old prev_size, which new format doesn't have.
        st->old_prev_size += unzigzag(w2);
        put_varint(out, w1);
        break;
      }
      case kEventRealloc: {
        stats.reallocs++;
        uint64_t w2 = must();
        put_varint(out, rebase_size(w1, kExtTypeShift, kEventRealloc));
        put_varint(out, w2);
        break;
      }
      case kEventMemalign: {
        stats.memaligns++;
        uint64_t w2 = must();
        put_varint(out, rebase_size(w1, kExtTypeShift, kEventMemalign));
        put_varint(out, w2);
        break;
      }
      default: {
        // Most likely: the buffer is declared larger than the events
        // actually in it, and next buffer's header follows.
        std::string dump;
        size_t end = s.offset();
        for (size_t i = end > 24 ? end - 24 : 0; i < end; i++) {
          char b[4];
          snprintf(b, sizeof(b), " %02x", in[i]);
          dump += b;
        }
        corrupt("unexpected event type 0x%x (word 0x%llx) inside buffer, at payload offset %zu of %zu "
                "(last bytes up to and including it:%s)",
                decode_type(w1), (unsigned long long)w1, end, in.size(), dump.c_str());
      }
    }
  }
}

class Output {
 public:
  void flush() {
    if (!buf.empty()) {
      if (fwrite(buf.data(), 1, buf.size(), stdout) != buf.size()) {
        die("write error");
      }
      stats.bytes_out += buf.size();
      buf.clear();
    }
  }
  std::vector<uint8_t> buf;
};

}  // namespace

int main(int argc, char** argv) {
  bool salvage = false;
  if (argc == 2 && strcmp(argv[1], "--salvage") == 0) {
    salvage = true;
  } else if (argc != 1) {
    fprintf(stderr, "usage: %s [--salvage] < old-trace > new-trace\n", argv[0]);
    return 2;
  }
  if (isatty(0) || isatty(1)) {
    // (Only catches interactive misuse; a non-tty stdin that never
    // delivers data will of course just block.)
    fprintf(stderr, "usage: %s [--salvage] < old-trace > new-trace\n", argv[0]);
    return 2;
  }
  FileSrc in(stdin);

  uint8_t head[4];
  size_t head_len = in.peek(head, sizeof(head));
  if (head_len == 0) {
    die("empty input");
  }
  if (head_len == sizeof(head)) {
    uint32_t first4;
    memcpy(&first4, head, sizeof(first4));
    if (first4 == kMagic) {
      die("input already starts with magic; refusing to convert");
    }
  }

  Output o;
  for (int i = 0; i < 4; i++) {
    o.buf.push_back(static_cast<uint8_t>(kMagic >> (8 * i)));
  }

  std::unordered_map<uint64_t, ThreadState> threads;
  std::vector<uint8_t> payload;
  std::vector<uint8_t> new_payload;
  bool seen_end = false;
  bool first = true;
  bool salvaged = false;

  // Info about the buffer currently being processed, for diagnostics.
  uint64_t cur_buf_offset = 0;  // input offset of payload start
  uint64_t cur_buf_thread = 0;
  uint64_t cur_buf_size = 0;
  uint64_t event_offset = 0;  // input offset of top-level event being processed

  for (;;) {
    Stats stats_before = stats;
    try {
      uint64_t w1;
      event_offset = in.offset();
      if (!read_varint(in, &w1)) {
        break;
      }
      unsigned type = decode_type(w1);
      if (first && type != kEventBuf) {
        die("input doesn't look like an old format trace (first event type is 0x%x, expected Buf)", type);
      }
      first = false;

      switch (type) {
        case kEventBuf: {
          uint64_t w2, w3;
          if (!read_varint(in, &w2) || !read_varint(in, &w3)) throw Truncated{};
          cur_buf_offset = in.offset();
          cur_buf_thread = w1 >> kTypeShift;
          cur_buf_size = w3;
          in.read_exact(&payload, w3);
          new_payload.clear();
          // Note, we stop at first buffer that isn't fully valid, so
          // thread state never gets updated by a half-valid buffer
          // that we keep going after.
          convert_payload(payload, &threads[cur_buf_thread], &new_payload);
          stats.bufs++;
          stats.bytes_in += w3;
          put_varint(&o.buf, w1);
          put_varint(&o.buf, w2);
          put_varint(&o.buf, new_payload.size());
          o.buf.insert(o.buf.end(), new_payload.begin(), new_payload.end());
          break;
        }
        case kEventDeath: {
          uint64_t w2;
          if (!read_varint(in, &w2)) throw Truncated{};
          threads.erase(w1 >> kExtTypeShift);
          stats.deaths++;
          put_varint(&o.buf, w1);
          put_varint(&o.buf, w2);
          break;
        }
        case kEventSyncBarrier: {
          uint64_t w2;
          if (!read_varint(in, &w2)) throw Truncated{};
          stats.barriers++;
          put_varint(&o.buf, w1);
          put_varint(&o.buf, w2);
          break;
        }
        case kEventEnd:
          put_varint(&o.buf, w1);
          seen_end = true;
          break;
        default:
          corrupt("unexpected top-level event type 0x%x (word 0x%llx) at input offset %llu", type,
                  (unsigned long long)w1, (unsigned long long)event_offset);
      }
    } catch (Truncated&) {
      fprintf(stderr, "convert-old-trace: WARNING: input ends in the middle of an event; dropping partial tail\n");
      break;
    } catch (Corrupt& c) {
      // Don't count events of the buffer we are discarding.
      uint64_t bytes_out = stats.bytes_out;
      stats = stats_before;
      stats.bytes_out = bytes_out;
      std::string where;
      if (cur_buf_offset) {
        char b[256];
        snprintf(b, sizeof(b), "; most recent buffer header: thread %llu, %llu bytes of payload at input offset %llu",
                 (unsigned long long)cur_buf_thread, (unsigned long long)cur_buf_size,
                 (unsigned long long)cur_buf_offset);
        where = b;
      }
      if (!salvage) {
        die("input is damaged: %s%s\n(use --salvage to keep everything before this point)", c.msg.c_str(),
            where.c_str());
      }
      fprintf(stderr,
              "convert-old-trace: WARNING: input is damaged: %s%s\nconvert-old-trace: WARNING: --salvage: "
              "stopping here; output has only the %llu buffers before it, and no End event\n",
              c.msg.c_str(), where.c_str(), (unsigned long long)stats.bufs);
      salvaged = true;
      break;
    }
    if (o.buf.size() >= (1 << 20)) {
      o.flush();
    }
    if (seen_end) {
      break;
    }
  }
  o.flush();
  if (fflush(stdout) != 0) {
    die("write error");
  }

  if (!seen_end && !salvaged) {
    fprintf(stderr, "convert-old-trace: WARNING: no End event found in input\n");
  } else if (seen_end && !in.at_eof()) {
    fprintf(stderr, "convert-old-trace: WARNING: input has data after End event (ignored)\n");
  }

  fprintf(stderr,
          "bufs=%llu mallocs=%llu frees=%llu sized_frees=%llu reallocs=%llu memaligns=%llu toks=%llu deaths=%llu "
          "barriers=%llu\npayload bytes: %llu -> total output bytes %llu\n",
          (unsigned long long)stats.bufs, (unsigned long long)stats.mallocs, (unsigned long long)stats.frees,
          (unsigned long long)stats.sized_frees, (unsigned long long)stats.reallocs,
          (unsigned long long)stats.memaligns, (unsigned long long)stats.toks, (unsigned long long)stats.deaths,
          (unsigned long long)stats.barriers, (unsigned long long)stats.bytes_in, (unsigned long long)stats.bytes_out);
  return 0;
}
