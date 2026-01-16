// -*- Mode: C++; c-basic-offset: 2; indent-tabs-mode: nil -*-
//
// Small multithreaded workload used to produce the golden trace (see
// regenerate.sh). It isn't built or run by the tests.
//
// It is made to exercise the trickier parts of trace decoding:
// objects allocated by one thread and freed by another (frees often
// land in the trace before their mallocs), short-lived threads that
// free other threads' objects and exit right away, realloc, memalign
// and a misc event (via ReleaseFreeMemory).

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

extern "C" void MallocExtension_ReleaseFreeMemory() __attribute__((weak));

namespace {

constexpr int kProducers = 4;
constexpr int kBatchesPerProducer = 40;
constexpr int kObjectsPerBatch = 200;

// Simple deterministic per-thread random numbers.
struct Rng {
  uint64_t state;
  uint64_t Next() {
    state = state * 6364136223846793005ULL + 1442695040888963407ULL;
    return state >> 33;
  }
};

size_t PickSize(Rng* rng) {
  uint64_t r = rng->Next() % 1000;
  if (r < 900) {
    return 8 + rng->Next() % 512;  // mostly small
  }
  if (r < 995) {
    return 4096 + rng->Next() % (60 << 10);  // some medium
  }
  return (1 << 20) + rng->Next() % (1 << 20);  // few large
}

using Batch = std::vector<void*>;

std::mutex mu;
std::condition_variable cv;
std::deque<Batch> queue;

void Producer(int id) {
  Rng rng{uint64_t(id) * 7919 + 1};
  for (int b = 0; b < kBatchesPerProducer; b++) {
    Batch batch;
    for (int i = 0; i < kObjectsPerBatch; i++) {
      void* p;
      uint64_t kind = rng.Next() % 20;
      if (kind == 0) {
        if (posix_memalign(&p, 64 << (rng.Next() % 6), PickSize(&rng)) != 0) {
          abort();
        }
      } else {
        p = malloc(PickSize(&rng));
        if (kind == 1) {
          p = realloc(p, PickSize(&rng));
        }
      }
      memset(p, 0, 8);
      batch.push_back(p);
    }

    // Some thread-local churn too. Note, asm prevents compiler from
    // optimizing malloc/free pair away.
    for (int i = 0; i < kObjectsPerBatch / 2; i++) {
      void* p = malloc(PickSize(&rng));
      asm volatile("" : : "r"(p) : "memory");
      free(p);
    }

    {
      std::lock_guard<std::mutex> l(mu);
      queue.push_back(std::move(batch));
    }
    cv.notify_one();
  }
}

// Short-lived: frees one batch (allocated by some producer) and exits.
void Consumer() {
  Batch batch;
  {
    std::unique_lock<std::mutex> l(mu);
    cv.wait(l, [] { return !queue.empty(); });
    batch = std::move(queue.front());
    queue.pop_front();
  }
  for (void* p : batch) {
    free(p);
  }
}

}  // namespace

int main() {
  std::vector<std::thread> producers;
  for (int i = 0; i < kProducers; i++) {
    producers.emplace_back(Producer, i);
  }

  constexpr int kTotalBatches = kProducers * kBatchesPerProducer;
  for (int b = 0; b < kTotalBatches; b++) {
    std::thread(Consumer).join();
    if (b == kTotalBatches / 2 && MallocExtension_ReleaseFreeMemory) {
      MallocExtension_ReleaseFreeMemory();
    }
  }

  for (auto& t : producers) {
    t.join();
  }
  return 0;
}
