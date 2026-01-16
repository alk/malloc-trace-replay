// -*- Mode: C++; c-basic-offset: 2; indent-tabs-mode: nil -*-
#ifndef THREAD_CONTEXTS_H
#define THREAD_CONTEXTS_H

#include <stddef.h>
#include <stdint.h>

// Per-thread malloc state management for replay.
//
// We replay all traced threads' events on a single OS thread. To
// still have malloc's per-thread state (thread caches etc) behave
// like in the traced program, each traced thread gets a "donor"
// thread. Donor threads do nothing but park, and we borrow their
// thread pointer (fsbase on x86-64), and thus all of their TLS
// (including whatever malloc keeps there), while replaying events of
// the corresponding traced thread. This works with any malloc
// implementation, without needing any special malloc API.
//
// Killing traced thread is done by letting its donor thread actually
// exit. So malloc's thread exit logic (TLS destructors etc) runs
// normally, on TLS that has replayed state.
//
// Note, switching thread pointer is safe only if no TLS-derived
// state (e.g. addresses of TLS variables, like errno's, or locks
// taken) stays live across switches. Replay loop naturally satisfies
// this.
//
// Note, things that read rseq area (e.g. sched_getcpu with recent
// glibc or rseq-based malloc implementations) will see donor's
// (stale) rseq area. Consider running with
// GLIBC_TUNABLES=glibc.pthread.rseq=0.
//
// x86-64 only for now.

// Must be called once, before any of the below, from the thread that
// will do the replay. Its own TLS becomes replayer's "own" context.
void InitThreadContexts();

// Makes traced thread `thread_id` current, creating its context
// (i.e. donor thread) on first use.
void SwitchToThread(uint64_t thread_id);

// Ends current traced thread with real thread-exit semantics (its
// donor thread exits). After that, replayer's own context is current.
void KillCurrentThread();

// Number of traced threads with live contexts.
size_t LiveThreadContexts();

// Runs enclosed code in replayer's own context (e.g. so that
// replayer's own mallocs don't land in traced thread's caches).
class OwnContextScope {
 public:
  OwnContextScope();
  ~OwnContextScope();

  OwnContextScope(const OwnContextScope&) = delete;
  OwnContextScope& operator=(const OwnContextScope&) = delete;

 private:
  uintptr_t saved_;
};

#endif  // THREAD_CONTEXTS_H
