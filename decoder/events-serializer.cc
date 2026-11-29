// -*- Mode: C++; c-basic-offset: 2; indent-tabs-mode: nil -*-
#include "decoder/events-serializer.h"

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

#include <deque>
#include <functional>
#include <memory>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "tracing/altvarint_codec.h"
#include "tracing/malloc_trace_encoder.h"
#include "common/mem-stream.h"

using tcmalloc::AltVarintCodec;
using tcmalloc::MallocTraceEncoder;

namespace events {
  struct Malloc {
    uint64_t token;
    uint64_t size;
  };
  struct Free {
    uint64_t token;
  };
  struct FreeSized {
    uint64_t token;
  };
  struct Realloc {
    uint64_t old_token;
    uint64_t new_token;
    uint64_t new_size;
  };
  struct Memalign {
    uint64_t token;
    uint64_t size;
    uint64_t alignment;
  };
  struct Tok {
    uint64_t ts;
    uint64_t cpu;
    uint64_t token_base;
  };
  struct Misc {
    const char* start;
    const char* end;
  };
} // namespace events

EventsReceiver::~EventsReceiver() {}

static void panic(const char *reason) {
  fprintf(stderr, "%s\n", reason);
  abort();
}


struct OuterEvent {
  uint8_t type;
  uint32_t cpu;
  uint64_t ts;
  uint64_t thread_id;
  const char *buf_start;
  const char *buf_end;
};

class OuterEvStream : public MemStream {
public:
  OuterEvStream(Mapper* mapper) : MemStream(mapper) {}
  ~OuterEvStream() {}

  bool next(OuterEvent *ev);
};

struct BufEvent {
  uint64_t ts;
  uint64_t cpu;
  uint64_t thread_id;
  uint64_t size;
};

bool OuterEvStream::next(OuterEvent *ev) {
  if (!has_more()) {
    return false;
  }

  memset(ev, 0, sizeof(*ev));

  uint64_t first_word;
  bool ok = try_read_varint(&first_word);
  if (!ok) {
    return false;
  }
  unsigned evtype = MallocTraceEncoder::DecodeType(first_word);
  ev->type = evtype;

  switch (evtype) {
    case MallocTraceEncoder::kEventDeath: {
      MallocTraceEncoder::DecodeDeath(ev, first_word, must_read_varint());
      break;
    }
    case MallocTraceEncoder::kEventBuf: {
      uint64_t second_word;
      uint64_t third_word;
      ok = try_read_varint(&second_word);
      if (!ok) {
        return false;
      }
      ok = try_read_varint(&third_word);
      if (!ok) {
        return false;
      }

      BufEvent buf;
      MallocTraceEncoder::DecodeBuffer(&buf, first_word, second_word, third_word);
      ev->thread_id = buf.thread_id;
      ev->ts = buf.ts;
      ev->cpu = buf.cpu;
      ok = try_advance_by(buf.size, &ev->buf_start);
      if (!ok) {
        return false;
      }
      ev->buf_end = ev->buf_start + buf.size;
      break;
    }
    case MallocTraceEncoder::kEventEnd:
      break;
    case MallocTraceEncoder::kEventSyncBarrier: {
      uint64_t second_word;
      ok = try_read_varint(&second_word);
      if (!ok) {
        return false;
      }
      MallocTraceEncoder::DecodeSyncBarrier(ev, first_word, second_word);
      break;
    }
    case MallocTraceEncoder::kEventMisc: {
      uint64_t second_word;
      uint64_t third_word;
      ok = try_read_varint(&second_word);
      if (!ok) {
        return false;
      }
      ok = try_read_varint(&third_word);
      if (!ok) {
        return false;
      }
      BufEvent buf;
      MallocTraceEncoder::DecodeMisc(&buf, first_word, second_word, third_word);
      ev->thread_id = buf.thread_id;
      ev->ts = buf.ts;
      ev->cpu = buf.cpu;
      ok = try_advance_by(buf.size, &ev->buf_start);
      if (!ok) {
        return false;
      }
      ev->buf_end = ev->buf_start + buf.size;
      break;
    }
  default:
    printf("unknown type: %u\n", evtype);
    abort();
  }

  return true;
}

class ThreadState {
public:
  explicit ThreadState(uint64_t thread_id) : thread_id(thread_id) {}

  const uint64_t thread_id;
  uint64_t prev_size = 0;
  uint64_t prev_token = 0;
  uint64_t malloc_tok_seq = 0;
  uint64_t last_ts;
  uint64_t last_cpu;

  template <typename T>
  void consume_malloc(T *m, uint64_t first_word) {
    MallocTraceEncoder::DecodeMalloc(m, first_word, &prev_size, &malloc_tok_seq);
  }

  template <typename T>
  void consume_free(T *f, uint64_t first_word) {
    MallocTraceEncoder::DecodeFree(f, first_word, &prev_token);
  }

  template <typename T>
  void consume_free_sized(T *f, uint64_t first_word) {
    MallocTraceEncoder::DecodeFreeSized(f, first_word, &prev_token);
  }

  template <typename T>
  void consume_realloc(T *r, uint64_t first_word, uint64_t second_word) {
    MallocTraceEncoder::DecodeRealloc(r, first_word, second_word,
                                       &prev_size, &prev_token, &malloc_tok_seq);
  }

  template <typename T>
  void consume_memalign(T *m, uint64_t first_word, uint64_t second_word) {
    MallocTraceEncoder::DecodeMemalign(m, first_word, second_word,
                                        &prev_size, &malloc_tok_seq);
  }

  template <typename T>
  void consume_tok(T *ev, uint64_t first_word,
                   uint64_t second_word) {
    MallocTraceEncoder::DecodeToken(ev, first_word, second_word);
    last_cpu = ev->cpu;
    last_ts = ev->ts;
    malloc_tok_seq = ev->token_base;
  }

  void update_with_buf(OuterEvent *ev) {
    last_cpu = ev->cpu;
    last_ts = ev->ts;
  }
};


struct InnerEvent {
  uint64_t type;
  union {
    events::Malloc malloc;
    events::Memalign memalign;
    events::Free free;
    events::FreeSized free_sized;
    events::Realloc realloc;
    events::Misc misc;
  };
};

static size_t mallocs_decoded;
static size_t frees_decoded;
static size_t sized_frees_decoded;
static size_t reallocs_decoded;
static size_t memaligns_decoded;
static size_t toks_decoded;

static __attribute__((destructor))
void dump_stats() {
  fprintf(stderr, "mallocs_decoded = %zu\n", mallocs_decoded);
  fprintf(stderr, "frees_decoded = %zu\n", frees_decoded);
  fprintf(stderr, "sized_frees_decoded = %zu\n", sized_frees_decoded);
  fprintf(stderr, "reallocs_decoded = %zu\n", reallocs_decoded);
  fprintf(stderr, "memaligns_decoded = %zu\n", memaligns_decoded);
  fprintf(stderr, "toks_decoded = %zu\n", toks_decoded);
}


class FullThreadState : public ThreadState {
public:
  FullThreadState(uint64_t thread_id) : ThreadState(thread_id) {}

  // Note, bufs has both Buf events (chunks of thread's events) and
  // thread's Misc events, in order. Which lets us emit misc events in
  // order with thread's other events.
  OuterEvent active_buf;
  InnerEvent last_event;
  std::unique_ptr<MemStream> active_stream;
  std::deque<OuterEvent> bufs;
  // Set when active_buf is Misc event, which wasn't yet emitted as
  // last_event.
  bool active_misc_pending{};
  bool dead{};
  bool signalled{};
  bool in_pending_frees{};

  bool update_last_event_inner() {
    memset(&last_event, 0, sizeof(last_event));
    if (!active_stream->has_more()) {
      return false;
    }

    uint64_t first_word = active_stream->must_read_varint();
    unsigned evtype = MallocTraceEncoder::DecodeType(first_word);
    last_event.type = evtype;
    switch (evtype) {
    case MallocTraceEncoder::kEventMalloc:
      mallocs_decoded++;
      consume_malloc(&last_event.malloc, first_word);
      break;
    case MallocTraceEncoder::kEventFree:
      frees_decoded++;
      consume_free(&last_event.free, first_word);
      break;
    case MallocTraceEncoder::kEventTok: {
      auto second_word = active_stream->must_read_varint();
      events::Tok tok;
      toks_decoded++;
      consume_tok(&tok, first_word, second_word);
      return update_last_event_inner();
    }
    case MallocTraceEncoder::kEventRealloc:
      reallocs_decoded++;
      consume_realloc(&last_event.realloc,
                      first_word, active_stream->must_read_varint());
      break;
    case MallocTraceEncoder::kEventMemalign:
      memaligns_decoded++;
      consume_memalign(&last_event.memalign,
                      first_word, active_stream->must_read_varint());
      break;
    case MallocTraceEncoder::kEventFreeSized:
      sized_frees_decoded++;
      consume_free_sized(&last_event.free_sized, first_word);
      break;
    default:
      panic("unknown type");
    }

    return true;
  }

  // Makes front of bufs active.
  void activate_front() {
    assert(active_stream.get() == nullptr);
    active_buf = bufs.front();
    if (active_buf.type == MallocTraceEncoder::kEventMisc) {
      // Misc event's payload isn't events, so its stream is empty.
      active_misc_pending = true;
      active_stream.reset(new ConstMemStream(active_buf.buf_end, active_buf.buf_end));
    } else {
      active_stream.reset(new ConstMemStream(active_buf.buf_start, active_buf.buf_end));
    }
  }

  bool update_last_event() {
    for (;;) {
      if (active_misc_pending) {
        active_misc_pending = false;
        memset(&last_event, 0, sizeof(last_event));
        last_event.type = MallocTraceEncoder::kEventMisc;
        last_event.misc.start = active_buf.buf_start;
        last_event.misc.end = active_buf.buf_end;
        return true;
      }
      if (update_last_event_inner()) {
        return true;
      }
      update_with_buf(&active_buf);

      bufs.pop_front();
      active_stream.reset();
      if (bufs.empty()) {
        return false;
      }
      activate_front();
    }
  }
};

struct ThreadStateHash {
  size_t operator ()(const FullThreadState& t) const noexcept {
    return std::hash<uint64_t>{}(t.thread_id);
  }
};

struct ThreadStateEq {
  constexpr bool operator()(const FullThreadState &lhs,
                            const FullThreadState &rhs) const {
    return lhs.thread_id == rhs.thread_id;
  }
};

struct ActiveThreadStateGreater {
  bool operator()(FullThreadState *a, FullThreadState *b) {
    return a->last_ts > b->last_ts;
  }
};

struct SerializeState {
  typedef std::unordered_set<FullThreadState,
                             ThreadStateHash,
                             ThreadStateEq> set_of_threads;

  typedef std::priority_queue<FullThreadState *,
                              std::vector<FullThreadState*>,
                              ActiveThreadStateGreater> threads_heap;

  set_of_threads threads;
  threads_heap heap;
  std::vector<FullThreadState*> to_die;
  std::unordered_map<uint64_t, FullThreadState*> pending_frees;

  static constexpr uint64_t kInvalidThreadID = ~uint64_t{0};
  uint64_t recv_thread_id = kInvalidThreadID;
  uint64_t recv_ts = 0;
  uint64_t recv_cpu = 0;

  void maybe_switch_thread(EventsReceiver *receiver,
                           FullThreadState* thread) {
    uint64_t thread_id = thread->thread_id;
    if (thread_id != recv_thread_id) {
      recv_thread_id = thread_id;
      receiver->SwitchThread(recv_thread_id);
    }
    if (thread->last_ts != recv_ts || thread->last_cpu != recv_cpu) {
      recv_ts = thread->last_ts;
      recv_cpu = thread->last_cpu;
      receiver->SetTS(recv_ts, recv_cpu);
    }
  }

  void add_allocated(uint64_t tok) {
    auto it = pending_frees.find(tok);
    if (it == pending_frees.end()) {
      return;
    }
    heap.push(it->second);
    it->second->in_pending_frees = false;
    pending_frees.erase(it);
  }

  FullThreadState *find_thread(uint64_t thread_id, bool may_insert) {
    auto it = threads.find(thread_id);
    if (it == threads.end()) {
      if (!may_insert) {
        panic("needed thread to exist");
      }
      it = threads.emplace(thread_id).first;
    }
    return const_cast<FullThreadState*>(&*it);
  }
};

void SerializeMallocEvents(Mapper* mapper, EventsReceiver* receiver) {
  OuterEvStream s(mapper);
  SerializeState state;

  {
    uint32_t magic = MallocTraceEncoder::kMagic;
    uint32_t actual_magic;
    const char* magic_ptr = s.get_ptr();
    s.advance_by(sizeof(magic));
    memcpy(&actual_magic, magic_ptr, sizeof(actual_magic));
    if (actual_magic != magic) {
      fprintf(stderr, "magic: 0x%08x\n", actual_magic);
      panic("magic header is missing");
    }
  }

  auto& heap = state.heap;

  bool seen_end = false;

  const char* last_barriers[2] = {mapper->GetBegin(), mapper->GetBegin()};
  int last_barriers_index = 0;

  while (!seen_end) {
    OuterEvent ev;
    for (;;) {
      bool ok = s.next(&ev);
      if (!ok) {
        seen_end = true;
        break;
      }
      if (ev.type == MallocTraceEncoder::kEventEnd
          || ev.type == MallocTraceEncoder::kEventSyncBarrier) {
        break;
      }
      switch (ev.type) {
      case MallocTraceEncoder::kEventBuf:
      case MallocTraceEncoder::kEventMisc: {
        // Note, misc events are queued with thread's chunks of events,
        // so that they're emitted in order with thread's other events
        // (tracer flushes thread's pending events before misc event).
        FullThreadState *thread = state.find_thread(ev.thread_id, true);
        assert(!thread->dead);
        bool was_empty = false;
        if (thread->bufs.empty()) {
          was_empty = true;
        }
        thread->bufs.push_back(ev);
        if (was_empty) {
          thread->activate_front();

          bool ok = thread->update_last_event();
          if (ok) {
            heap.push(thread);
          }
        }
        break;
      }
      case MallocTraceEncoder::kEventDeath: {
        FullThreadState *thread = state.find_thread(ev.thread_id, false);
        assert(!thread->dead);
        thread->dead = true;
        state.to_die.push_back(thread);
        break;
      }
      default:
        panic("unknown type");
      }
    }
    if (ev.type == MallocTraceEncoder::kEventEnd) {
      seen_end = true;
    } else {
      last_barriers_index = (last_barriers_index + 1) % 2;
      const char* prev_ptr = last_barriers[last_barriers_index];
      s.unrealize_up_to(prev_ptr);
      last_barriers[last_barriers_index] = s.get_ptr();
    }

    while (!heap.empty()) {
      FullThreadState* thread = heap.top();
      assert(thread->active_stream.get() != nullptr);
      assert(!thread->bufs.empty());
      uint64_t last_ts = thread->last_ts;
      bool processed = false;
      constexpr uint64_t kEmptyTok = ~uint64_t{0};
      uint64_t new_tok = kEmptyTok;
      uint64_t wait_tok;
      InnerEvent *ev = &thread->last_event;
      switch (ev->type) {
      case MallocTraceEncoder::kEventMisc:
        state.maybe_switch_thread(receiver, thread);
        receiver->Misc(ev->misc.start, ev->misc.end - ev->misc.start);
        processed = true;
        break;
      case MallocTraceEncoder::kEventMalloc:
        new_tok = ev->malloc.token;
        state.maybe_switch_thread(receiver, thread);
        receiver->Malloc(ev->malloc.token,
                         ev->malloc.size);
        processed = true;
        break;
      case MallocTraceEncoder::kEventMemalign:
        new_tok = ev->memalign.token;
        state.maybe_switch_thread(receiver, thread);
        receiver->Memalign(ev->memalign.token,
                           ev->memalign.size,
                           ev->memalign.alignment);
        processed = true;
        break;
      case MallocTraceEncoder::kEventFree:
        wait_tok = ev->free.token;
        if (receiver->HasAllocated(wait_tok)) {
          processed = true;
          state.maybe_switch_thread(receiver, thread);
          receiver->Free(wait_tok);
        }
        break;
      case MallocTraceEncoder::kEventFreeSized:
        wait_tok = ev->free_sized.token;
        if (receiver->HasAllocated(wait_tok)) {
          processed = true;
          state.maybe_switch_thread(receiver, thread);
          receiver->FreeSized(wait_tok);
        }
        break;
      case MallocTraceEncoder::kEventRealloc:
        wait_tok = ev->realloc.old_token;
        if (receiver->HasAllocated(wait_tok)) {
          processed = true;
          new_tok = ev->realloc.new_token;
          state.maybe_switch_thread(receiver, thread);
          receiver->Realloc(ev->realloc.old_token,
                            ev->realloc.new_token, ev->realloc.new_size);
        }
        break;
      default:
        panic("unknown event");
      }

      assert(processed || new_tok == kEmptyTok);

      if (processed) {
        bool ok = thread->update_last_event();
        if (!ok) {
          if (thread->dead) {
            receiver->KillCurrentThread();
            thread->signalled = true;
          }
          heap.pop();
        } else if (thread->last_ts != last_ts) {
          heap.pop();
          heap.push(thread);
        }
      } else {
        heap.pop();
        thread->in_pending_frees = true;
        assert(state.pending_frees.count(wait_tok) == 0);
        state.pending_frees.insert({wait_tok, thread});
      }

      // now that we're not expecting thread to be at the top of heap,
      // we can process adding new token to allocated which may "wake
      // up" some pending frees (and thus add some thread to heap)
      if (new_tok != kEmptyTok) {
        state.add_allocated(new_tok);
      }

      if (processed && receiver->ShouldStop()) {
        return;
      }
    }

    if (!state.pending_frees.empty()) {
      fprintf(stderr, "\n\ngot a case with %d threads in pending frees\n", int(state.pending_frees.size()));
    }

    std::vector<FullThreadState*> next_to_die;
    for (auto thread : state.to_die) {
      assert(thread->dead);
      // Note, dead thread may still be waiting on pending free (with
      // some of its events still in bufs). So we only assert empty
      // bufs after the in_pending_frees check below.
      if (thread->in_pending_frees) {
        assert(!thread->signalled);
        next_to_die.push_back(thread);
        continue;
      }
      if (!thread->signalled) {
        receiver->SwitchThread(thread->thread_id);
        receiver->KillCurrentThread();
        state.recv_thread_id = SerializeState::kInvalidThreadID;
      }
      assert(thread->bufs.empty());
      assert(thread->active_stream.get() == nullptr);
      state.threads.erase(*thread);
    }
    state.to_die.swap(next_to_die);

    receiver->Barrier();
  }
}
