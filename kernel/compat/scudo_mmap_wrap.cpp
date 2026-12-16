// SPDX-License-Identifier: GPL-3.0-or-later

// Keeps large unhinted anonymous reservations (specifically Bionic Scudo's 8.25 GiB
// primary_reserve, allocated before main()) above the guest virtual address ceiling
// (kGuestHiMac = 192 GiB). On kernels such as HarmonyOS NEXT / DroiTong that satisfy
// huge unhinted mmap64() calls bottom-up from 0x10000, this prevents Scudo from
// overlapping [kGuestLo, kGuestHiDefault) = [4 GiB, 96 GiB).
#include <errno.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/types.h>

#include <atomic>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

namespace {

// Reserve large unhinted host mappings starting at 336 GiB:
// - safely above libikernel.so (256 GiB) and HarmonyOS's [vdso]/brk ASLR window
//   (observed at 256..320 GiB),
// - safely below 39-bit ARM64 stack/linker/top-down mmap space (448..512 GiB).
constexpr uint64_t kHighBase = 0x5400000000ull;   // 336 GiB
constexpr uint64_t kHighLimit = 0x7000000000ull;  // 448 GiB
constexpr size_t kLargeThreshold = 64ull << 20;   // 64 MiB

std::atomic<uint64_t> g_high_cursor{kHighBase};

}  // namespace

extern "C" void* __real_mmap64(void* addr, size_t len, int prot, int flags, int fd, off64_t off);
extern "C" void* __real_mmap(void* addr, size_t len, int prot, int flags, int fd, off_t off);

static void* map_high_if_large(void* addr, size_t len, int prot, int flags, int fd, off64_t off) {
  if (addr == nullptr && !(flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) && len >= kLargeThreshold) {
    const uint64_t step = ((static_cast<uint64_t>(len) + 0x1fffffull) & ~0x1fffffull) + (16ull << 20);
    for (int attempt = 0; attempt < 16; ++attempt) {
      uint64_t cand = g_high_cursor.fetch_add(step, std::memory_order_relaxed);
      if (cand + len > kHighLimit) break;
      int saved_errno = errno;
      void* p = __real_mmap64(reinterpret_cast<void*>(cand), len, prot,
                              flags | MAP_FIXED_NOREPLACE, fd, off);
      if (p != MAP_FAILED) return p;
      int map_err = errno;
      errno = saved_errno;
      // HarmonyOS NEXT returns EFAULT (not EEXIST) when MAP_FIXED_NOREPLACE collides
      // with special kernel mappings such as [vdso]; skip past and retry.
      if (map_err != EEXIST && map_err != EFAULT && map_err != EINVAL) break;
    }
  }
  return __real_mmap64(addr, len, prot, flags, fd, off);
}

extern "C" void* __wrap_mmap64(void* addr, size_t len, int prot, int flags, int fd, off64_t off) {
  return map_high_if_large(addr, len, prot, flags, fd, off);
}

extern "C" void* __wrap_mmap(void* addr, size_t len, int prot, int flags, int fd, off_t off) {
  return map_high_if_large(addr, len, prot, flags, fd, static_cast<off64_t>(off));
}
