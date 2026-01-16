// -*- Mode: C++; c-basic-offset: 2; indent-tabs-mode: nil -*-
#ifndef REPLAY_BASE_BASICTYPES_H_
#define REPLAY_BASE_BASICTYPES_H_

// Minimal stand-in for gperftools' base/basictypes.h. It provides just
// what tracing/ headers (verbatim copies of gperftools' src/tracing
// headers) need, so that those copies can stay unmodified.

#define ALWAYS_INLINE inline __attribute__((always_inline))
#define PREDICT_TRUE(x) __builtin_expect(!!(x), 1)
#define PREDICT_FALSE(x) __builtin_expect(!!(x), 0)
#define CACHELINE_ALIGNED __attribute__((aligned(64)))

#endif  // REPLAY_BASE_BASICTYPES_H_
