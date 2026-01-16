// -*- Mode: C++; c-basic-offset: 2; indent-tabs-mode: nil -*-
#include "common/mem-stream.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>

static void panic(const char *reason) {
  fprintf(stderr, "%s\n", reason);
  abort();
}

MemStream::MemStream(Mapper* mapper) : begin_(mapper->GetBegin()), mapper_(mapper) {
  realized_start_ = end_ = ptr_ = begin_;
}

bool MemStream::realize_more(uint64_t min_amount) {
  size_t realize_amount = ptr_ - realized_start_ + std::max(min_amount, kRealizeSize);
  size_t got_amount = mapper_->Realize(realized_start_, realize_amount);

  end_ = realized_start_ + got_amount;
  return (uint64_t(end_ - ptr_) >= min_amount);
}

const char* MemStream::advance_by_slow(uint64_t amount) {
  const char* retval = ptr_;
  bool ok = realize_more(amount);

  if (!ok) {
    if (!permissive_advance_) {
      panic("trying to realize with min_amount beyond end of data");
    }
    ptr_ = end_ + 1;
    return retval;
  }

  ptr_ += amount;
  return retval;
}

uint64_t MemStream::read_varint_slow() {
  realize_more(0);
  if (has_at_least_varint()) {
    return must_read_varint();
  }
  // Near the end of data: decode from a copy, so that decoder doesn't
  // read past the end.
  char tmp[AltVarintCodec::kMaxSize] = {};
  memcpy(tmp, ptr_, end_ - ptr_);
  AltVarintCodec::DecodeResult<uint64_t> res = AltVarintCodec::DecodeUnsigned(tmp);
  advance_by(res.advance); // will abort if we've read past eof
  return res.value;
}

static constexpr int kUnrealizeStep = 128 << 20;

void MemStream::unrealize_up_to(const char* ptr) {
  assert(ptr >= realized_start_);
  if (ptr - realized_start_ < kUnrealizeStep) {
    return;
  }

  ptr -= reinterpret_cast<uintptr_t>(ptr) & 4095;
  size_t got_amount = mapper_->Realize(ptr, end_ - ptr);
  if (ptr + got_amount < end_) {
    abort();
  }
  realized_start_ = ptr;
  end_ = realized_start_ + got_amount;
}
