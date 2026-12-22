// SPDX-License-Identifier: GPL-3.0-or-later

#include "vm.h"
#include "swap_record.h"

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <mutex>

#include "compat/host_caps.h"
#include "identity.h"
#include "log.h"
#include "memobj.h"
#include "shm.h"

namespace idroid::vm {
namespace {

constexpr uint64_t kMaxPages = (kGuestHiMax - kGuestLo) / kPage;
uint64_t g_bits[kMaxPages / 64];  // 1 = used
std::atomic_flag g_lock = ATOMIC_FLAG_INIT;
uint64_t g_alloc_cur = 0;  // next-fit page cursor for kAllocHint
uint64_t g_heap_cur = 0;   // next-fit page cursor for kHeapRangeLo
std::atomic<uint64_t> g_used_pages{0};  // total 1-bits in g_bits (includes nesting range)

constexpr int kMaxRoRanges = 256;
Range g_ro_ranges[kMaxRoRanges];
int g_nro_ranges = 0;
uint64_t g_ro_lo = 0, g_ro_hi = 0;
std::atomic<bool> g_ro_dirty{false};
}  // namespace
void clear_ro_writes();
namespace {

// Non-mandatory host mappings (such as [vdso]) that reside inside [kGuestLo, g_guest_hi)
// on some kernels (e.g. HarmonyOS NEXT). Kept out of the guest allocator and never
// overwritten by reset/reset_keeping/release.
constexpr int kMaxHostHoles = 16;
Range g_host_holes[kMaxHostHoles];
int g_nhost_holes = 0;

bool overlaps_ro_cache(uint64_t addr, uint64_t len) {
  int n = g_nro_ranges;
  if (!n || !len) return false;
  uint64_t end = addr + len;
  if (end <= g_ro_lo || addr >= g_ro_hi) return false;
  int lo = 0, hi = n;
  while (lo < hi) {
    int mid = (lo + hi) >> 1;
    if (g_ro_ranges[mid].hi <= addr) lo = mid + 1;
    else hi = mid;
  }
  return lo < n && g_ro_ranges[lo].lo < end;
}

bool any_used(uint64_t lo_addr, uint64_t hi_addr) {
  if (hi_addr <= lo_addr) return false;
  uint64_t p = (lo_addr - kGuestLo) / kPage;
  uint64_t end = (hi_addr - kGuestLo) / kPage;
  uint64_t w = p >> 6, w_end = end >> 6;
  if (w == w_end) {
    uint64_t mask = ((1ull << (end - p)) - 1) << (p & 63);
    return (g_bits[w] & mask) != 0;
  }
  if (p & 63) {
    if (g_bits[w] & (~0ull << (p & 63))) return true;
    ++w;
  }
  for (; w < w_end; ++w)
    if (g_bits[w]) return true;
  if (end & 63) {
    if (g_bits[w_end] & ((1ull << (end & 63)) - 1)) return true;
  }
  return false;
}

struct Guard {
  Guard() {
    while (g_lock.test_and_set(std::memory_order_acquire)) {
#if defined(__aarch64__)
      asm volatile("yield" ::: "memory");
#endif
    }
  }
  ~Guard() { g_lock.clear(std::memory_order_release); }
};

// Returns the first used page index in [p, p + n), or UINT64_MAX if all n pages are free.
uint64_t first_used_in_range(uint64_t p, uint64_t n) {
  uint64_t end = p + n;
  uint64_t w = p >> 6, w_end = end >> 6;
  if (w == w_end) {
    uint64_t mask = ((1ull << n) - 1) << (p & 63);
    uint64_t v = g_bits[w] & mask;
    return v ? (w << 6) + static_cast<uint64_t>(__builtin_ctzll(v)) : UINT64_MAX;
  }
  if (p & 63) {
    uint64_t mask = ~0ull << (p & 63);
    uint64_t v = g_bits[w] & mask;
    if (v) return (w << 6) + static_cast<uint64_t>(__builtin_ctzll(v));
    ++w;
  }
  for (; w < w_end; ++w) {
    if (g_bits[w]) return (w << 6) + static_cast<uint64_t>(__builtin_ctzll(g_bits[w]));
  }
  if (end & 63) {
    uint64_t mask = (1ull << (end & 63)) - 1;
    uint64_t v = g_bits[w_end] & mask;
    if (v) return (w_end << 6) + static_cast<uint64_t>(__builtin_ctzll(v));
  }
  return UINT64_MAX;
}

void set_range_bits(uint64_t p, uint64_t n, bool v) {
  if (!n) return;
  uint64_t end = p + n;
  uint64_t w = p >> 6, w_end = end >> 6;
  uint64_t delta = 0;
  auto apply = [&](uint64_t idx, uint64_t mask) {
    uint64_t old = g_bits[idx];
    if (v) {
      uint64_t added = mask & ~old;
      if (added) {
        g_bits[idx] = old | mask;
        delta += static_cast<uint64_t>(__builtin_popcountll(added));
      }
    } else {
      uint64_t removed = mask & old;
      if (removed) {
        g_bits[idx] = old & ~mask;
        delta += static_cast<uint64_t>(__builtin_popcountll(removed));
      }
    }
  };
  if (w == w_end) {
    apply(w, ((1ull << (end - p)) - 1) << (p & 63));
  } else {
    if (p & 63) {
      apply(w, ~0ull << (p & 63));
      ++w;
    }
    const uint64_t fill = v ? ~0ull : 0ull;
    for (; w < w_end; ++w) {
      uint64_t old = g_bits[w];
      if (old != fill) {
        g_bits[w] = fill;
        delta += static_cast<uint64_t>(__builtin_popcountll(v ? ~old : old));
      }
    }
    if (end & 63) apply(w_end, (1ull << (end & 63)) - 1);
  }
  if (delta) {
    if (v) g_used_pages.fetch_add(delta, std::memory_order_relaxed);
    else g_used_pages.fetch_sub(delta, std::memory_order_relaxed);
  }
}

void set_range(uint64_t p, uint64_t n, bool v) { set_range_bits(p, n, v); }

// Clears allocator bits in [lo, hi) while leaving [kNestingStart, kNestingEnd) marked used,
// keeping the nesting range's bitmap pages untouched and shared across forks.
void clear_outside_nesting(uint64_t lo, uint64_t hi) {
  if (lo < kNestingStart) {
    uint64_t end = hi < kNestingStart ? hi : kNestingStart;
    set_range((lo - kGuestLo) / kPage, (end - lo) / kPage, false);
  }
  if (hi > kNestingEnd) {
    uint64_t start = lo > kNestingEnd ? lo : kNestingEnd;
    set_range((start - kGuestLo) / kPage, (hi - start) / kPage, false);
  }
}

void mark_host_holes_used() {
  for (int i = 0; i < g_nhost_holes; ++i) {
    set_range((g_host_holes[i].lo - kGuestLo) / kPage,
              (g_host_holes[i].hi - g_host_holes[i].lo) / kPage, true);
  }
}

void reset_span_skip_holes(uint64_t lo, uint64_t hi) {
  uint64_t cur = lo;
  for (int i = 0; i < g_nhost_holes; ++i) {
    const auto& h = g_host_holes[i];
    if (h.hi <= cur) continue;
    if (h.lo >= hi) break;
    if (h.lo > cur) {
      if (any_used(cur, h.lo)) {
        mmap(reinterpret_cast<void*>(cur), h.lo - cur, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
      }
      clear_outside_nesting(cur, h.lo);
    }
    cur = h.hi < hi ? h.hi : hi;
  }
  if (cur < hi) {
    if (any_used(cur, hi)) {
      mmap(reinterpret_cast<void*>(cur), hi - cur, PROT_NONE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    }
    clear_outside_nesting(cur, hi);
  }
}

}  // namespace

bool in_ro_cache(uint64_t addr, uint64_t len) { return overlaps_ro_cache(addr, len); }

bool overlaps_host_hole(uint64_t a, uint64_t len) {
  if (!g_nhost_holes) return false;
  const uint64_t end = len ? a + len : a + 1;
  for (int i = 0; i < g_nhost_holes; ++i) {
    if (a < g_host_holes[i].hi && end > g_host_holes[i].lo) return true;
  }
  return false;
}

bool try_reserve_all() {
  if (identity::mac()) g_guest_hi = kGuestHiMac;
  g_nhost_holes = 0;
  void* r = mmap(reinterpret_cast<void*>(kGuestLo), g_guest_hi - kGuestLo, PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
  if (r == reinterpret_cast<void*>(kGuestLo)) {
    set_range((kNestingStart - kGuestLo) / kPage, (kNestingEnd - kNestingStart) / kPage, true);
    memobj::bump_maps_gen();
    return true;
  }

  // Single contiguous reservation collided with an existing host mapping (e.g., [vdso]
  // placed inside [kGuestLo, g_guest_hi) on HarmonyOS NEXT). Inspect /proc/self/maps and
  // carve around any non-mandatory holes, failing if a mandatory fixed iOS region is taken.
  FILE* f = fopen("/proc/self/maps", "r");
  if (!f) return false;
  Range holes[kMaxHostHoles];
  int nholes = 0;
  bool overflow = false;
  char line[512];
  while (fgets(line, sizeof line, f)) {
    unsigned long long lo = 0, hi = 0;
    if (sscanf(line, "%llx-%llx", &lo, &hi) != 2) continue;
    if (hi <= kGuestLo || lo >= g_guest_hi) continue;
    uint64_t hlo = round_down(lo < kGuestLo ? kGuestLo : lo);
    uint64_t hhi = round_up(hi > g_guest_hi ? g_guest_hi : hi);
    // Reject collisions with mandatory fixed guest ranges: executable/stack/shared cache
    // [kGuestLo, kAllocHint) or commpages [kNestingStart, kNestingEnd).
    if ((hlo < kAllocHint && hhi > kGuestLo) ||
        (hlo < kNestingEnd && hhi > kNestingStart)) {
      fclose(f);
      return false;
    }
    if (nholes > 0 && hlo <= holes[nholes - 1].hi) {
      if (hhi > holes[nholes - 1].hi) holes[nholes - 1].hi = hhi;
    } else if (nholes < kMaxHostHoles) {
      holes[nholes++] = {hlo, hhi};
    } else {
      overflow = true;
      break;
    }
  }
  fclose(f);
  if (overflow || nholes == 0) return false;

  Range reserved[kMaxHostHoles + 1];
  int nres = 0;
  uint64_t cur = kGuestLo;
  for (int i = 0; i <= nholes; ++i) {
    uint64_t end = (i < nholes) ? holes[i].lo : g_guest_hi;
    if (end > cur) {
      void* seg = mmap(reinterpret_cast<void*>(cur), end - cur, PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
      if (seg != reinterpret_cast<void*>(cur)) {
        for (int j = 0; j < nres; ++j)
          munmap(reinterpret_cast<void*>(reserved[j].lo), reserved[j].hi - reserved[j].lo);
        return false;
      }
      reserved[nres++] = {cur, end};
    }
    if (i < nholes) cur = holes[i].hi;
  }

  for (int i = 0; i < nholes; ++i) g_host_holes[i] = holes[i];
  g_nhost_holes = nholes;
  set_range((kNestingStart - kGuestLo) / kPage, (kNestingEnd - kNestingStart) / kPage, true);
  mark_host_holes_used();
  memobj::bump_maps_gen();
  for (int i = 0; i < nholes; ++i) {
    ILOG(kVm, "carved host VA hole %#llx..%#llx inside guest range",
         static_cast<unsigned long long>(holes[i].lo),
         static_cast<unsigned long long>(holes[i].hi));
  }
  return true;
}

void reserve_all() {
  if (!try_reserve_all()) {
    fatal("cannot reserve the guest range %#llx..%#llx: %s", (unsigned long long)kGuestLo,
          (unsigned long long)g_guest_hi, strerror(errno));
  }
}

void reset() {
  memobj::reset_local();
  if (g_nhost_holes == 0) {
    mmap(reinterpret_cast<void*>(kGuestLo), g_guest_hi - kGuestLo, PROT_NONE,
         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    // (Not memset: untouched pages of the map stay shared with the parent.)
    clear_outside_nesting(kGuestLo, g_guest_hi);
  } else {
    uint64_t cur = kGuestLo;
    for (int i = 0; i <= g_nhost_holes; ++i) {
      uint64_t end = (i < g_nhost_holes) ? g_host_holes[i].lo : g_guest_hi;
      if (end > cur) {
        mmap(reinterpret_cast<void*>(cur), end - cur, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
        clear_outside_nesting(cur, end);
      }
      if (i < g_nhost_holes) cur = g_host_holes[i].hi;
    }
  }
  set_range((kNestingStart - kGuestLo) / kPage, (kNestingEnd - kNestingStart) / kPage, true);
  mark_host_holes_used();
  g_alloc_cur = 0;
  g_heap_cur = 0;
  g_lock.clear();
  memobj::bump_maps_gen();
}

void reset_keeping(const Range* kept, int nkept) {
  memobj::reset_local();
  uint64_t cur = kGuestLo;
  for (int i = 0; i < nkept; ++i) {
    if (kept[i].lo > cur) {
      reset_span_skip_holes(cur, kept[i].lo);
    }
    if (kept[i].hi > cur) cur = kept[i].hi;
  }
  if (cur < g_guest_hi) {
    reset_span_skip_holes(cur, g_guest_hi);
  }
  g_alloc_cur = 0;
  g_heap_cur = 0;
  g_lock.clear();
  set_range((kNestingStart - kGuestLo) / kPage, (kNestingEnd - kNestingStart) / kPage, true);
  mark_host_holes_used();
  for (int i = 0; i < nkept; ++i)
    set_range((kept[i].lo - kGuestLo) / kPage, (kept[i].hi - kept[i].lo) / kPage, true);
  memobj::bump_maps_gen();
}

void set_ro_cache_ranges(const Range* ranges, int nranges) {
  g_nro_ranges = nranges > kMaxRoRanges ? 0 : nranges;
  for (int i = 0; i < g_nro_ranges; ++i) g_ro_ranges[i] = ranges[i];
  g_ro_lo = g_nro_ranges ? g_ro_ranges[0].lo : 0;
  g_ro_hi = g_nro_ranges ? g_ro_ranges[g_nro_ranges - 1].hi : 0;
  g_ro_dirty.store(false, std::memory_order_relaxed);
  clear_ro_writes();
}

// Which pages of the read-only cache this process wrote (or mapped over), as merged ranges: a
// swap saves those pages, since a restore starts from the cache launchd's process holds. Kept
// without allocating, since code is also rewritten from the fault handler.
constexpr int kMaxRoWrites = 512;
Range g_ro_writes[kMaxRoWrites];
int g_nro_writes = 0;
bool g_ro_writes_lost = false;
std::atomic_flag g_ro_writes_lock = ATOMIC_FLAG_INIT;
swaprec::Static s_ro_writes{"ro_cache_writes", g_ro_writes, sizeof g_ro_writes,
                            [] { return sizeof(Range) * static_cast<size_t>(g_nro_writes); }};
swaprec::Static s_nro_writes{"ro_cache_write_count", &g_nro_writes, sizeof g_nro_writes};
swaprec::Static s_ro_writes_lost{"ro_cache_writes_lost", &g_ro_writes_lost, sizeof g_ro_writes_lost};

void clear_ro_writes() {
  while (g_ro_writes_lock.test_and_set(std::memory_order_acquire)) {
  }
  g_nro_writes = 0;
  g_ro_writes_lost = false;
  g_ro_writes_lock.clear(std::memory_order_release);
}

void note_ro_cache_write(uint64_t addr, uint64_t len) {
  if (!overlaps_ro_cache(addr, len)) return;
  g_ro_dirty.store(true, std::memory_order_relaxed);
  Range r{round_down(addr), round_up(addr + len)};
  while (g_ro_writes_lock.test_and_set(std::memory_order_acquire)) {
  }
  // Merge with every range it touches, then keep it.
  for (int i = 0; i < g_nro_writes;) {
    const Range& o = g_ro_writes[i];
    if (o.hi >= r.lo && o.lo <= r.hi) {
      r.lo = std::min(r.lo, o.lo), r.hi = std::max(r.hi, o.hi);
      g_ro_writes[i] = g_ro_writes[--g_nro_writes];
    } else {
      ++i;
    }
  }
  if (g_nro_writes < kMaxRoWrites)
    g_ro_writes[g_nro_writes++] = r;
  else
    g_ro_writes_lost = true;
  g_ro_writes_lock.clear(std::memory_order_release);
}

bool ro_cache_writes(Range* out, int max, int* n) {
  while (g_ro_writes_lock.test_and_set(std::memory_order_acquire)) {
  }
  const bool ok = !g_ro_writes_lost && g_nro_writes <= max;
  *n = ok ? g_nro_writes : 0;
  if (ok) memcpy(out, g_ro_writes, sizeof(Range) * static_cast<size_t>(g_nro_writes));
  g_ro_writes_lock.clear(std::memory_order_release);
  return ok;
}

// In a child forked from a multithreaded process (swap_in.cpp's restore child): the lock may be
// another thread's, which the child has not.
void reset_lock_after_fork() { g_lock.clear(std::memory_order_release); }

bool ro_cache_dirty() { return g_ro_dirty.load(std::memory_order_relaxed); }
void clear_ro_cache_dirty() {
  g_ro_dirty.store(false, std::memory_order_relaxed);
  clear_ro_writes();
}

void mark(uint64_t addr, uint64_t len, bool v) {
  Guard g;
  uint64_t p = (addr - kGuestLo) / kPage, n = round_up(len) / kPage;
  set_range(p, n, v);
  if (!v) {
    if (g_alloc_cur == p + n) g_alloc_cur = p;
    if (g_heap_cur == p + n) g_heap_cur = p;
  }
}

bool is_free(uint64_t addr, uint64_t len) {
  if (!range_in_guest(addr, len)) return false;
  Guard g;
  uint64_t p = (addr - kGuestLo) / kPage, n = round_up(len) / kPage;
  return n == 0 || first_used_in_range(p, n) == UINT64_MAX;
}

uint64_t mapped_bytes() {
  constexpr uint64_t kNestingPages = (kNestingEnd - kNestingStart) / kPage;
  uint64_t used = g_used_pages.load(std::memory_order_relaxed);
  return (used > kNestingPages ? used - kNestingPages : 0) * kPage;
}

uint64_t allocate(uint64_t len, uint64_t hint, uint64_t align) {
  uint64_t n = round_up(len) / kPage;
  if (n == 0) return 0;
  uint64_t step = align / kPage;
  Guard g;
  auto search = [&](uint64_t from, uint64_t to) -> uint64_t {
    uint64_t p = step == 1 ? from : (from + step - 1) / step * step;
    while (p + n <= to) {
      uint64_t w = p >> 6;
      uint64_t bit = p & 63;
      uint64_t rem = g_bits[w] >> bit;
      if (rem == (~0ull >> bit)) {
        uint64_t next_p = (w + 1) << 6;
        while (next_p + n <= to && g_bits[next_p >> 6] == ~0ull) next_p += 64;
        p = step == 1 ? next_p : (next_p + step - 1) / step * step;
        continue;
      }
      if (rem & 1) {
        uint64_t next_p = p + static_cast<uint64_t>(__builtin_ctzll(~rem));
        p = step == 1 ? next_p : (next_p + step - 1) / step * step;
        continue;
      }
      uint64_t hit = first_used_in_range(p, n);
      if (hit == UINT64_MAX) {
        set_range(p, n, true);
        return kGuestLo + p * kPage;
      }
      uint64_t next_p = hit + 1;
      p = step == 1 ? next_p : (next_p + step - 1) / step * step;
    }
    return UINT64_MAX;
  };
  uint64_t h = hint < kGuestLo ? 0 : (round_down(hint) - kGuestLo) / kPage;
  uint64_t top = (g_guest_hi - kGuestLo) / kPage;
  uint64_t* cur = hint == kAllocHint ? &g_alloc_cur : (hint == kHeapRangeLo ? &g_heap_cur : nullptr);
  // Keep default-range allocations in [kAllocHint, kDefaultRangeEnd) before spilling above,
  // and heap-range allocations in [kHeapRangeLo, kHeapRangeHi) before spilling.
  uint64_t pref_hi = hint == kAllocHint ? (kDefaultRangeEnd - kGuestLo) / kPage
                   : (hint == kHeapRangeLo ? (kHeapRangeHi - kGuestLo) / kPage : top);
  uint64_t r = UINT64_MAX;
  if (cur && *cur >= h && *cur < pref_hi) {
    r = search(*cur, pref_hi);
    if (r == UINT64_MAX && *cur > h) {
      uint64_t wrap_hi = *cur + n < pref_hi ? *cur + n : pref_hi;
      r = search(h, wrap_hi);
    }
  } else {
    r = search(h, pref_hi);
  }
  if (r == UINT64_MAX && pref_hi < top) r = search(pref_hi, top);
  if (r == UINT64_MAX && h) r = search(0, h + n < top ? h + n : top);
  if (r == UINT64_MAX) return 0;
  if (cur) {
    uint64_t end_p = (r - kGuestLo) / kPage + n;
    if (end_p >= h && end_p <= pref_hi) *cur = end_p;
  }
  return r;
}

void release(uint64_t addr, uint64_t len) {
  len = round_up(len);
  if (overlaps_host_hole(addr, len)) return;
  memobj::on_unmap(addr, len);
  note_ro_cache_write(addr, len);
  ILOG(kVm, "release %#llx+%#llx", (unsigned long long)addr, (unsigned long long)len);
  mmap(reinterpret_cast<void*>(addr), len, PROT_NONE,
       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  mark(addr, len, false);
  memobj::bump_maps_gen();
}

bool is_heap_tag(uint32_t tag) {
  switch (tag) {
    case 2: case 3: case 4: case 7: case 9: case 12: case 13: case 42: case 43: case 45:
    case 51: case 53: case 70: case 88: case 89: case 100:
      return true;
    default:
      return false;
  }
}

int map_anon(uint64_t* addr_io, uint64_t size, uint64_t mask, uint32_t flags, int prot) {
  uint64_t len = round_up(size);
  if (!len) return 4;  // KERN_INVALID_ARGUMENT
  uint64_t addr = *addr_io;
  uint64_t align = kPage;
  if (mask >= kPage) align = mask + 1;
  if (flags & 1) {  // VM_FLAGS_ANYWHERE
    bool heap = is_heap_tag(flags >> 24);
    uint64_t lo = heap ? kHeapRangeLo : kGuestLo, hi = heap ? kHeapRangeHi : kDefaultRangeEnd;
    uint64_t hint = (addr >= lo && addr < hi) ? addr : (heap ? kHeapRangeLo : kAllocHint);
    addr = allocate(len, hint, align);
    if (addr && (addr < lo || addr + len > hi)) {  // spilled out of its range
      mark(addr, len, false);
      addr = 0;
    }
    if (!addr) return 3;  // KERN_NO_SPACE
  } else if (addr < kGuestLo || (addr & (kPage - 1))) {
    return 1;  // KERN_INVALID_ADDRESS
  } else if (!range_in_guest(addr, len)) {
    return 3;  // KERN_NO_SPACE (e.g. macOS libmalloc 40-bit fixed pointer-range probe)
  } else if (!(flags & 0x4000) && !is_free(addr, len)) {
    return 3;
  }
  if (!(flags & 1)) note_ro_cache_write(addr, len);
  memobj::on_unmap(addr, len);
  int lflags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED;
  if (len >= (256ull << 20)) lflags |= MAP_NORESERVE;
  if (mmap(reinterpret_cast<void*>(addr), len, prot, lflags, -1, 0) == MAP_FAILED)
    return 3;
  mark(addr, len, true);
  memobj::bump_maps_gen();
  *addr_io = addr;
  ILOG(kVm, "vm_map anon %#llx+%#llx flags %#x prot %d", (unsigned long long)addr,
       (unsigned long long)len, flags, prot);
  return 0;
}

namespace {

// Promotes a private file-backed [addr, addr + len) range into an anonymous private mapping
// with `target_prot` in one atomic mremap step so concurrent threads executing in the same
// 16 KiB page never fault and Android SELinux FILE__EXECMOD denials on dirtied app_data_file
// pages are avoided. Never used on MAP_SHARED mappings so shared alias coherence is preserved.
bool promote_private_exec_anon(void* at, uint64_t addr, uint64_t len, int target_prot) {
  void* copy = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (copy == MAP_FAILED) return false;
  memcpy(copy, at, len);
  if (mprotect(copy, len, target_prot) != 0 ||
      mremap(copy, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, at) == MAP_FAILED) {
    munmap(copy, len);
    return false;
  }
  __builtin___clear_cache(reinterpret_cast<char*>(addr), reinterpret_cast<char*>(addr + len));
  return true;
}

void patch_exec_svc_to_udf(uint64_t addr, uint64_t len) {
  constexpr uint32_t kSvcInsn = 0xD4001001u;
  constexpr uint32_t kUdf = compat::kSvcTrapUdf;
  uint8_t page_buf[kPage];
  for (uint64_t page = addr; page < addr + len; page += kPage) {
    const auto* w = reinterpret_cast<const uint32_t*>(page);
    bool found = false;
    for (size_t i = 0; i < kPage / 4; ++i) {
      if (w[i] == kSvcInsn) { found = true; break; }
    }
    if (!found) continue;
    memcpy(page_buf, w, kPage);
    auto* pw = reinterpret_cast<uint32_t*>(page_buf);
    for (size_t i = 0; i < kPage / 4; ++i) {
      if (pw[i] == kSvcInsn) pw[i] = kUdf;
    }
    write_code(page, page_buf, kPage);
  }
}

}  // namespace

int protect(uint64_t a, uint64_t size, int prot) {
  uint64_t addr = round_down(a), len = round_up(a + size - addr);
  if (!len) return 0;
  if (!range_in_guest(addr, len)) return 1;
  const bool ro_hit = overlaps_ro_cache(addr, len);
  if (prot & PROT_WRITE) note_ro_cache_write(addr, len);
  memobj::Region cur_reg{};
  const bool have_private_reg = ((ro_hit && (prot & PROT_WRITE) && !(prot & PROT_EXEC)) || (prot & PROT_EXEC)) &&
                                memobj::region(addr, &cur_reg) && cur_reg.lo <= addr &&
                                addr + len <= cur_reg.hi && !cur_reg.shared;
  const bool was_exec_ro = ro_hit && (prot & PROT_WRITE) && !(prot & PROT_EXEC) &&
                           len <= (4ull << 20) && have_private_reg && (cur_reg.prot & PROT_EXEC);
  memobj::on_protect(addr, len, prot);
  struct BumpOnExit {
    ~BumpOnExit() { memobj::bump_maps_gen(); }
  } bump;
  void* at = reinterpret_cast<void*>(addr);
  auto finish_exec = [&]() -> int {
    if (!compat::caps().has_seccomp_trap && !ro_hit && (prot & PROT_EXEC) && (prot & PROT_READ))
      patch_exec_svc_to_udf(addr, len);
    return 0;
  };
  if (was_exec_ro) {
    // Keep PROT_EXEC intact while a live private dyld_shared_cache code page is made writable
    // so concurrent threads executing in the same 16 KiB page do not fault.
    int rwx = prot | PROT_EXEC;
    if (mprotect(at, len, rwx) == 0 || promote_private_exec_anon(at, addr, len, rwx)) return 0;
  }
  if (mprotect(at, len, prot) == 0) return finish_exec();
  // Recover from Android SELinux EACCES (FILE__EXECMOD) when restoring PROT_EXEC on a dirtied
  // private file-backed mapping.
  if (errno == EACCES && (prot & PROT_EXEC) && have_private_reg && len <= (16ull << 20)) {
    if (cur_reg.prot & PROT_READ) {
      if (promote_private_exec_anon(at, addr, len, prot)) return finish_exec();
    } else if (mprotect(at, len, PROT_READ) == 0) {
      if (promote_private_exec_anon(at, addr, len, prot)) return finish_exec();
      mprotect(at, len, cur_reg.prot);
    }
  }
  return 2;  // KERN_PROTECTION_FAILURE
}

int deallocate(uint64_t a, uint64_t size) {
  uint64_t addr = round_down(a), len = round_up(a + size - addr);
  if (len && range_in_guest(addr, len)) release(addr, len);
  return 0;
}

bool write_code(uint64_t addr, const void* bytes, size_t n, bool keep) {
  uint64_t page = round_down(addr), len = round_up(addr + n) - page;
  memobj::prepare_write(page, len);
  if (!keep) note_ro_cache_write(page, len);
  void* at = reinterpret_cast<void*>(page);
  if (mprotect(at, len, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
    memcpy(reinterpret_cast<void*>(addr), bytes, n);
    mprotect(at, len, PROT_READ | PROT_EXEC);
  } else {
    void* copy = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (copy == MAP_FAILED) return false;
    memcpy(copy, at, len);
    memcpy(static_cast<char*>(copy) + (addr - page), bytes, n);
    if (mprotect(copy, len, PROT_READ | PROT_EXEC) != 0 ||
        mremap(copy, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, at) == MAP_FAILED) {
      munmap(copy, len);
      return false;
    }
  }
  __builtin___clear_cache(reinterpret_cast<char*>(addr), reinterpret_cast<char*>(addr + n));
  memobj::bump_maps_gen();
  return true;
}

// ---- memory mapped twice -------------------------------------------------------------------------

namespace {

// The range whose writers make_shareable holds, and when it let them go: a write fault
// taken while it held may reach its handler after.
std::mutex g_share_lock;  // one make_shareable at a time
std::atomic<uint64_t> g_held_lo{0}, g_held_hi{0};
std::atomic<uint32_t> g_holding{0};  // 1 while the range is held
std::atomic<int64_t> g_released_ns{0};

int64_t monotonic_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

bool pwrite_all(int fd, const uint8_t* buf, size_t len, uint64_t off) {
  size_t done = 0;
  while (done < len) {
    ssize_t n = pwrite(fd, buf + done, len - done, static_cast<off_t>(off + done));
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    done += static_cast<size_t>(n);
  }
  return true;
}

enum class ShareSource { kAlreadyShared, kPrivateAnon, kOther };

// Inspects /proc/self/maps under g_share_lock to verify what backs [addr, addr + len) right now:
// another concurrent remap may already have turned the range into a shared memfd mapping (whose
// fresh PTEs are not faulted in yet, so skipping absent PTEs would lose data), or part of the
// range may be file-backed.
ShareSource classify_share_source(uint64_t addr, uint64_t len) {
  int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return ShareSource::kOther;
  const uint64_t end = addr + len;
  uint64_t covered = addr;
  bool all_private_anon = true;
  bool already_shared = false;
  bool done = false;
  char chunk[4096];
  char line[1024];
  size_t ll = 0;
  auto parse_line = [&]() {
    line[ll] = '\0';
    ll = 0;
    unsigned long long lo = 0, hi = 0;
    char perms[8] = {};
    int pos = 0;
    if (sscanf(line, "%llx-%llx %7s %*x %*s %*s%n", &lo, &hi, perms, &pos) < 3) return;
    if (hi <= covered) return;
    if (lo > covered) {
      all_private_anon = false;
      done = true;
      return;
    }
    if (lo <= addr && end <= hi && perms[3] == 's' && perms[0] == 'r') {
      already_shared = true;
      done = true;
      return;
    }
    const char* p = line + pos;
    while (*p == ' ' || *p == '\t') ++p;
    const bool anon = (*p == '\0' || *p == '[');
    if (perms[3] != 'p' || perms[0] != 'r' || !anon) {
      all_private_anon = false;
      done = true;
      return;
    }
    covered = hi < end ? hi : end;
    if (covered >= end) done = true;
  };
  for (;;) {
    ssize_t got = read(fd, chunk, sizeof chunk);
    if (got < 0) {
      if (errno == EINTR) continue;
      all_private_anon = false;
      break;
    }
    if (got == 0) break;
    for (ssize_t i = 0; i < got && !done; ++i) {
      if (chunk[i] != '\n') {
        if (ll < sizeof line - 1) line[ll++] = chunk[i];
        continue;
      }
      parse_line();
    }
    if (done) break;
  }
  if (!done && ll > 0) parse_line();
  close(fd);
  if (already_shared) return ShareSource::kAlreadyShared;
  return (all_private_anon && covered >= end) ? ShareSource::kPrivateAnon : ShareSource::kOther;
}

// Copies only populated (present or swap-backed) host pages of private anonymous [addr, addr+len)
// into `fd` via /proc/self/pagemap so untouched pages stay sparse in the memfd while zram-swapped
// pages are still faulted in and preserved. Returns false if pagemap cannot be read.
bool copy_populated_pages(int fd, uint64_t addr, uint64_t len) {
  const long hpage_raw = sysconf(_SC_PAGESIZE);
  const uint64_t hpage = hpage_raw > 0 ? static_cast<uint64_t>(hpage_raw) : 4096ull;
  if (len < 4 * kPage || ((addr | len) & (hpage - 1)) != 0) return false;
  int pm = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
  if (pm < 0) return false;

  constexpr size_t kBatch = 2048;
  constexpr uint64_t kPresentOrSwap = (1ull << 63) | (1ull << 62);
  uint64_t entries[kBatch];
  const uint64_t total_pages = len / hpage;

  for (uint64_t base = 0; base < total_pages;) {
    const size_t batch = static_cast<size_t>(total_pages - base < kBatch ? total_pages - base : kBatch);
    const size_t want_bytes = batch * sizeof(uint64_t);
    const uint64_t pm_off = ((addr / hpage) + base) * sizeof(uint64_t);
    size_t got_bytes = 0;
    while (got_bytes < want_bytes) {
      ssize_t r = pread(pm, reinterpret_cast<uint8_t*>(entries) + got_bytes, want_bytes - got_bytes,
                        static_cast<off_t>(pm_off + got_bytes));
      if (r < 0 && errno == EINTR) continue;
      if (r <= 0) {
        close(pm);
        return false;
      }
      got_bytes += static_cast<size_t>(r);
    }

    size_t i = 0;
    while (i < batch) {
      if ((entries[i] & kPresentOrSwap) == 0) {
        ++i;
        continue;
      }
      size_t j = i + 1;
      while (j < batch && (entries[j] & kPresentOrSwap) != 0) ++j;
      const uint64_t off = (base + i) * hpage;
      const size_t chunk = (j - i) * static_cast<size_t>(hpage);
      if (!pwrite_all(fd, reinterpret_cast<const uint8_t*>(addr + off), chunk, off)) {
        for (uint64_t o = off; o < off + chunk; o += hpage)
          (void)!pwrite(fd, reinterpret_cast<const void*>(addr + o), static_cast<size_t>(hpage),
                        static_cast<off_t>(o));
      }
      i = j;
    }
    base += batch;
  }
  close(pm);
  return true;
}

}  // namespace

bool make_shareable(uint64_t addr, uint64_t len, int prot) {
  memobj::prepare_write(addr, len);
  memobj::forget_region(addr, len);
  note_ro_cache_write(addr, len);
  std::lock_guard<std::mutex> hold(g_share_lock);
  const ShareSource kind = classify_share_source(addr, len);
  if (kind == ShareSource::kAlreadyShared) return true;
  int fd = static_cast<int>(syscall(SYS_memfd_create, "ikernel-twice", 1 /*MFD_CLOEXEC*/));
  if (fd < 0) return false;
  if (ftruncate(fd, static_cast<off_t>(len)) != 0) {
    close(fd);
    return false;
  }
  void* at = reinterpret_cast<void*>(addr);
  g_held_lo = addr;
  g_held_hi = addr + len;
  g_holding = 1;
  // Read-only while its bytes move, so they are the same in the file as in the memory it
  // replaces.
  mprotect(at, len, PROT_READ);
  const bool sparse_ok = (kind == ShareSource::kPrivateAnon) && copy_populated_pages(fd, addr, len);
  if (!sparse_ok &&
      !pwrite_all(fd, static_cast<const uint8_t*>(at), static_cast<size_t>(len), 0)) {
    // Some of it cannot be read: page by page, and such a page stays zero.
    for (uint64_t o = 0; o < len; o += kPage)
      (void)!pwrite(fd, reinterpret_cast<void*>(addr + o), kPage, static_cast<off_t>(o));
  }
  const bool ok = mmap(at, len, prot, MAP_SHARED | MAP_FIXED, fd, 0) != MAP_FAILED;
  if (!ok) mprotect(at, len, prot);
  memobj::bump_maps_gen();
  close(fd);
  g_released_ns = monotonic_ns();
  g_holding = 0;
  syscall(SYS_futex, &g_holding, FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
  return ok;
}

bool share_at(uint64_t src, uint64_t len, uint64_t dst) {
  memobj::on_unmap(dst, len);
  note_ro_cache_write(dst, len);
  // An old size of 0 maps a shared mapping's pages again and leaves the mapping where it is.
  bool ok = mremap(reinterpret_cast<void*>(src), 0, len, MREMAP_MAYMOVE | MREMAP_FIXED,
                   reinterpret_cast<void*>(dst)) != MAP_FAILED;
  memobj::bump_maps_gen();
  return ok;
}

bool write_held(uint64_t addr) {
  if (addr < g_held_lo.load() || addr >= g_held_hi.load()) return false;
  while (g_holding.load() == 1) shm::wait(&g_holding, 1, 100 * 1000000ll);
  // One taken while the range was held; a fault there long after it is another matter.
  return monotonic_ns() - g_released_ns.load() < 2 * 1000000000ll;
}


// ---- the swap record (swap_record.h) --------------------------------------------------------
// Which guest pages are taken (the bitmap, as its words that are not zero), the allocation
// cursors, the read-only cache ranges and the host's holes in the guest range.
namespace {
struct VmHead {
  uint64_t guest_hi, alloc_cur, heap_cur, used_pages, ro_lo, ro_hi;
  int32_t nro, nholes;
  bool ro_dirty;
};
void vm_save(swaprec::Writer& w) {
  w.begin(swaprec::tag("VMAP"));
  VmHead h{};
  h.guest_hi = g_guest_hi;
  h.alloc_cur = g_alloc_cur;
  h.heap_cur = g_heap_cur;
  h.used_pages = g_used_pages.load();
  h.ro_lo = g_ro_lo;
  h.ro_hi = g_ro_hi;
  h.nro = g_nro_ranges;
  h.nholes = g_nhost_holes;
  h.ro_dirty = g_ro_dirty.load();
  w.put(h);
  w.put(g_ro_ranges, sizeof(Range) * static_cast<size_t>(g_nro_ranges));
  w.put(g_host_holes, sizeof(Range) * static_cast<size_t>(g_nhost_holes));
  // As runs of equal words that are not zero (the shared cache alone is thousands of full
  // words in a row).
  constexpr uint32_t kWords = kMaxPages / 64;
  uint32_t n = 0;
  for (uint32_t i = 0; i < kWords;) {
    if (!g_bits[i]) { ++i; continue; }
    uint32_t j = i + 1;
    while (j < kWords && g_bits[j] == g_bits[i]) ++j;
    ++n;
    i = j;
  }
  w.put(n);
  for (uint32_t i = 0; i < kWords;) {
    if (!g_bits[i]) { ++i; continue; }
    uint32_t j = i + 1;
    while (j < kWords && g_bits[j] == g_bits[i]) ++j;
    w.put(i);
    w.put(j - i);
    w.put(g_bits[i]);
    i = j;
  }
  w.end();
}

// Under g_lock. Tears down only the bitmap's words that are set (writing all of it would make
// every page of it this process's own), the cursors and the counts, and rebuilds them with the
// read-only cache ranges and the host holes. The guest range is the boot's, the same in every
// process: one that differs refuses the record.
bool vm_load(const uint8_t* rec, size_t size, char* why, size_t len) {
  constexpr uint32_t kWords = kMaxPages / 64;
  for (uint32_t i = 0; i < kWords; ++i)
    if (g_bits[i]) g_bits[i] = 0;
  g_alloc_cur = g_heap_cur = 0;
  g_used_pages.store(0);
  swaprec::Reader r(rec, size);
  VmHead h;
  auto bad = [&] {
    snprintf(why, len, "unreadable");
    return false;
  };
  if (!r.open(swaprec::tag("VMAP")) || !r.get(h) || h.nro < 0 || h.nro > kMaxRoRanges || h.nholes < 0 ||
      h.nholes > kMaxHostHoles || !r.get(g_ro_ranges, sizeof(Range) * static_cast<size_t>(h.nro)) ||
      !r.get(g_host_holes, sizeof(Range) * static_cast<size_t>(h.nholes)))
    return bad();
  if (h.guest_hi != g_guest_hi) {
    snprintf(why, len, "another guest range");
    return false;
  }
  g_nro_ranges = h.nro;
  g_ro_lo = h.ro_lo;
  g_ro_hi = h.ro_hi;
  g_ro_dirty.store(h.ro_dirty);
  g_nhost_holes = h.nholes;
  g_alloc_cur = h.alloc_cur;
  g_heap_cur = h.heap_cur;
  g_used_pages.store(h.used_pages);
  uint32_t n;
  if (!r.get(n)) return bad();
  for (uint32_t k = 0; k < n; ++k) {
    uint32_t i, count;
    uint64_t bits;
    if (!r.get(i) || !r.get(count) || i >= kWords || count > kWords - i || !r.get(bits)) return bad();
    for (uint32_t m = 0; m < count; ++m) g_bits[i + m] = bits;
  }
  return true;
}
}  // namespace

bool swap_save(swaprec::Writer& w, char* why, size_t len) {
  Guard hold;
  vm_save(w);
  return true;
}

bool swap_load(const uint8_t* rec, size_t n, char* why, size_t len) {
  Guard hold;
  return vm_load(rec, n, why, len);
}

swaprec::RoundTrip swap_round_trip(swaprec::Writer& w) {
  swaprec::RoundTrip t{"vm", false, 0, ""};
  Guard hold;
  const size_t at = w.size();
  vm_save(w);
  t.bytes = w.size() - at;
  std::vector<uint8_t> first(w.bytes().begin() + static_cast<long>(at), w.bytes().end());
  if (!vm_load(first.data(), first.size(), t.why, sizeof t.why)) return t;
  swaprec::Writer again;
  vm_save(again);
  if (again.bytes() != first) {
    snprintf(t.why, sizeof t.why, "differs after rebuilding");
    return t;
  }
  t.ok = true;
  return t;
}

}  // namespace idroid::vm
