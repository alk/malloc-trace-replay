// -*- Mode: C++; c-basic-offset: 2; indent-tabs-mode: nil -*-
#include "replayer/thread-contexts.h"

#include <assert.h>
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <asm/prctl.h>

#include <atomic>
#include <unordered_map>

#if !defined(__x86_64__)
#error "thread contexts switching is only implemented for x86-64 for now"
#endif

#ifndef HWCAP2_FSGSBASE
#define HWCAP2_FSGSBASE (1 << 1)
#endif

namespace {

// Thread pointer is what ELF TLS ABI calls the register that points
// to the thread's TCB/TLS (fsbase on x86-64, tpidr_el0 on aarch64, tp
// on riscv). Only Get/SetThreadPointer (and have_fsgsbase) below are
// arch-specific.
uintptr_t own_thread_pointer;
uintptr_t current_thread_pointer;

// Whether we can use (unprivileged) rdfsbase/wrfsbase
// instructions. Otherwise we fall back to (much slower) arch_prctl
// syscall.
bool have_fsgsbase;

__attribute__((noinline)) uintptr_t GetThreadPointer() {
  uintptr_t value;
  if (have_fsgsbase) {
    asm volatile("rdfsbase %0" : "=r"(value));
    return value;
  }
  if (syscall(SYS_arch_prctl, ARCH_GET_FS, &value) != 0) {
    perror("arch_prctl(ARCH_GET_FS)");
    abort();
  }
  return value;
}

// Note, noinline (together with callers being noinline too) ensures
// that compiler doesn't keep any TLS-derived state across the switch.
__attribute__((noinline)) void SetThreadPointer(uintptr_t value) {
  if (value == current_thread_pointer) {
    return;
  }
  if (have_fsgsbase) {
    asm volatile("wrfsbase %0" : : "r"(value) : "memory");
  } else if (syscall(SYS_arch_prctl, ARCH_SET_FS, value) != 0) {
    perror("arch_prctl(ARCH_SET_FS)");
    abort();
  }
  current_thread_pointer = value;
}

void FutexWait(std::atomic<int>* addr, int value) {
  syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, value, nullptr, nullptr, 0);
}

void FutexWake(std::atomic<int>* addr) {
  syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
}

struct Donor {
  enum State : int {
    kStarting,
    kParked,
    kExitRequested,
  };

  pthread_t thread;
  uintptr_t thread_pointer = 0;
  std::atomic<int> state{kStarting};
};

constexpr size_t kDonorStackSize = 256 << 10;

void* DonorThread(void* arg) {
  Donor* donor = static_cast<Donor*>(arg);

  donor->thread_pointer = GetThreadPointer();
  donor->state.store(Donor::kParked, std::memory_order_release);
  FutexWake(&donor->state);

  // Note, while we're parked, replayer uses our TLS. So we must not
  // do anything other than waiting here.
  int state;
  while ((state = donor->state.load(std::memory_order_acquire)) != Donor::kExitRequested) {
    FutexWait(&donor->state, state);
  }

  // Returning runs normal thread exit logic, i.e. TLS destructors
  // (and thus malloc's thread exit logic) on TLS that has replayed
  // malloc state.
  return nullptr;
}

std::unordered_map<uint64_t, Donor*> donors;
uint64_t current_thread_id;
Donor* current_donor;

Donor* CreateDonor() {
  // Note, caller ensures we're in own context.
  Donor* donor = new Donor;

  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, kDonorStackSize);
  int rv = pthread_create(&donor->thread, &attr, DonorThread, donor);
  pthread_attr_destroy(&attr);
  if (rv != 0) {
    errno = rv;
    perror("pthread_create");
    abort();
  }

  int state;
  while ((state = donor->state.load(std::memory_order_acquire)) == Donor::kStarting) {
    FutexWait(&donor->state, state);
  }

  return donor;
}

}  // namespace

void InitThreadContexts() {
  have_fsgsbase = (getauxval(AT_HWCAP2) & HWCAP2_FSGSBASE) != 0;
  own_thread_pointer = current_thread_pointer = GetThreadPointer();
}

__attribute__((noinline)) void SwitchToThread(uint64_t thread_id) {
  assert(current_donor == nullptr || current_thread_id != thread_id);

  Donor* donor;
  {
    OwnContextScope own;
    auto it = donors.find(thread_id);
    if (it != donors.end()) {
      donor = it->second;
    } else {
      donor = CreateDonor();
      donors.emplace(thread_id, donor);
    }
  }

  current_thread_id = thread_id;
  current_donor = donor;
  SetThreadPointer(donor->thread_pointer);
}

__attribute__((noinline)) void KillCurrentThread() {
  assert(current_donor != nullptr);
  Donor* donor = current_donor;
  current_donor = nullptr;

  SetThreadPointer(own_thread_pointer);

  donor->state.store(Donor::kExitRequested, std::memory_order_release);
  FutexWake(&donor->state);
  // Waits until donor's exit (including TLS destructors) is complete.
  int rv = pthread_join(donor->thread, nullptr);
  if (rv != 0) {
    errno = rv;
    perror("pthread_join");
    abort();
  }

  donors.erase(current_thread_id);
  delete donor;
}

size_t LiveThreadContexts() {
  return donors.size();
}

__attribute__((noinline)) OwnContextScope::OwnContextScope() : saved_(current_thread_pointer) {
  SetThreadPointer(own_thread_pointer);
}

__attribute__((noinline)) OwnContextScope::~OwnContextScope() {
  SetThreadPointer(saved_);
}
