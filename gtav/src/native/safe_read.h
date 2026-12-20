#pragma once
// Copies memory that may be unmapped without faulting (false if any of it is unreadable):
// process_vm_readv on Linux/Android, mach_vm_read_overwrite on macOS, ReadProcessMemory on Windows.

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <rex/system/kernel_state.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <mach/mach.h>
#if !TARGET_OS_IPHONE
#include <mach/mach_vm.h>
#endif
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/uio.h>
#include <unistd.h>
#endif

namespace gtav::native {
// Physical guest RAM and its 0xA0000000 / 0xC0000000 / 0xE0000000 aliases stay mapped
// (draw_guard only write-protects). A Mach/process_vm copy of those pages was a syscall
// per texture header on the render thread. The 4 KB virtual heaps can still be unmapped,
// so those keep the safe path.
inline bool GuestPhysicalReadable(const void* src, size_t size) {
  if (!size) return true;
  auto* state = REX_KERNEL_STATE();
  auto* mem = state ? state->memory() : nullptr;
  if (!mem) return false;
  const auto p = reinterpret_cast<uintptr_t>(src);
  if (auto* phys = mem->physical_membase()) {
    const auto base = reinterpret_cast<uintptr_t>(phys);
    // 512 MB, plus the 4 KB host offset some heaps add on 16 KB / 64 KB pages.
    if (p >= base && size <= 0x20001000 && p - base <= 0x20001000 - size) return true;
  }
  auto* virt = mem->virtual_membase();
  if (!virt) return false;
  const auto vbase = reinterpret_cast<uintptr_t>(virt);
  if (p < vbase || p - vbase >= 0x100000000ull) return false;
  const uint32_t va = mem->HostToGuestVirtual(src);
  const uint32_t end = va + uint32_t(size);
  if (end < va) return false;
  return (va >= 0xA0000000u && end <= 0xE0000000u) || (va >= 0xE0000000u && end <= 0xFFD00000u);
}

inline bool SafeReadMemory(void* dst, const void* src, size_t size) {
  if (GuestPhysicalReadable(src, size)) {
    std::memcpy(dst, src, size);
    return true;
  }
#if defined(_WIN32)
  SIZE_T got = 0;
  return ReadProcessMemory(GetCurrentProcess(), src, dst, size, &got) && got == size;
#elif defined(__APPLE__) && TARGET_OS_IPHONE
  // mach_vm.h is unsupported in the iOS SDK; vm_read_overwrite is the same call.
  vm_size_t got = 0;
  return vm_read_overwrite(mach_task_self(), vm_address_t(uintptr_t(src)), size,
                           vm_address_t(uintptr_t(dst)), &got) == KERN_SUCCESS &&
         got == size;
#elif defined(__APPLE__)
  mach_vm_size_t got = 0;
  return mach_vm_read_overwrite(mach_task_self(), mach_vm_address_t(uintptr_t(src)), size,
                                mach_vm_address_t(uintptr_t(dst)), &got) == KERN_SUCCESS &&
         got == size;
#else
  iovec local{dst, size}, remote{const_cast<void*>(src), size};
  return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == ssize_t(size);
#endif
}
}  // namespace gtav::native
