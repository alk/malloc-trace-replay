// -*- Mode: C++; c-basic-offset: 2; indent-tabs-mode: nil -*-
#ifndef MEM_STREAM_H
#define MEM_STREAM_H

#include <stdint.h>

#include "common/fd-input-mapper.h"
#include "tracing/altvarint_codec.h"

using tcmalloc::AltVarintCodec;

// Sequential reader of (varint-encoded) trace data, which "realizes"
// (i.e. maps/reads in) input via Mapper as it goes, and lets earlier
// parts be released via unrealize_up_to.
class MemStream {
public:
  explicit MemStream(Mapper* mapper);
  virtual ~MemStream() {}

  uint64_t must_read_varint();
  const char* advance_by(uint64_t amount);

  bool has_more() {
    if (ptr_ < end_) {
      return true;
    }
    realize_more(0);
    return ptr_ < end_;
  }

  bool try_advance_by(uint64_t amount, const char** place) {
    permissive_advance_ = true;
    const char* old_ptr = advance_by(amount);
    permissive_advance_ = false;
    if (ptr_ > end_) {
      ptr_ = end_;
      return false;
    }
    *place = old_ptr;
    return true;
  }

  bool try_read_varint(uint64_t* place);

  const char* get_ptr() {
    return ptr_;
  }

  void unrealize_up_to(const char* ptr);

private:
  static constexpr uint64_t kRealizeSize = 1 << 20;

  bool has_at_least_varint() {
    return ptr_ + AltVarintCodec::kMaxSize <= end_;
  }

  bool realize_more(uint64_t min_amount);
  uint64_t read_varint_slow();
  const char* advance_by_slow(uint64_t amount);

  const char *ptr_;
  const char *end_;
  const char *realized_start_;
  const char *const begin_;
  Mapper* const mapper_;
  bool permissive_advance_{};
};

inline const char* MemStream::advance_by(uint64_t amount) {
  const char* retval = ptr_;

  if (uint64_t(end_ - ptr_) >= amount) {
    ptr_ += amount;
    return retval;
  }
  return advance_by_slow(amount);
}

inline uint64_t MemStream::must_read_varint() {
  if (!has_at_least_varint()) {
    return read_varint_slow();
  }
  AltVarintCodec::DecodeResult<uint64_t> res = AltVarintCodec::DecodeUnsigned(ptr_);
  advance_by(res.advance);
  return res.value;
}

inline bool MemStream::try_read_varint(uint64_t* place) {
  if (has_at_least_varint()) {
    AltVarintCodec::DecodeResult<uint64_t> res = AltVarintCodec::DecodeUnsigned(ptr_);
    advance_by(res.advance);
    *place = res.value;
    return true;
  }

  permissive_advance_ = true;
  uint64_t result = read_varint_slow();
  permissive_advance_ = false;

  if (ptr_ > end_) {
    ptr_ = end_;
    return false;
  }

  *place = result;
  return true;
}

class ConstMapperHolder {
public:
  ConstMapperHolder(const char* begin, const char* end)
    : const_mapper_(begin, end - begin) {
  }
  virtual ~ConstMapperHolder() {};
protected:
  ConstMapper const_mapper_;
};

// MemStream over given memory range.
class ConstMemStream : public ConstMapperHolder, public MemStream {
public:
  ConstMemStream(const char* begin, const char* end)
    : ConstMapperHolder(begin, end), MemStream(&const_mapper_) {
  }
};

#endif  // MEM_STREAM_H
