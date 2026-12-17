// SPDX-License-Identifier: GPL-3.0-or-later
// Process swapping, phase 3: a frozen process's guest memory into memfds (swap_out.h).
//
// /proc/self/smaps names each mapping and says how much of it exists (Rss, Swap) and how much
// of a file mapping is no longer the file's (Anonymous). HarmonyOS refuses reads of pagemap, so
// pages are found from those, mincore and the contents:
// - anonymous memory: the pages that are not all zero (where nothing is swapped out, only among
//   the resident ones), each mapping into a sparse memfd that a restore maps MAP_PRIVATE;
// - a file mapping with private pages: the pages that differ from the file;
// - the read-only shared cache: the pages vm noted as written (a restore starts from the cache
//   launchd's process holds).
#include "swap_out.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>

#include "swap_record.h"
#include "vm.h"

namespace idroid::swapout {
namespace {

constexpr uint64_t kTwiceMax = 256ull << 20;

uint64_t fnv(uint64_t h, const void* p, size_t n) {
  const auto* b = static_cast<const uint8_t*>(p);
  for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
  return h;
}
constexpr uint64_t kFnvBasis = 14695981039346656037ull;

int new_memfd(const char* name) { return static_cast<int>(syscall(SYS_memfd_create, name, 1 /*MFD_CLOEXEC*/)); }

bool all_zero(const void* p, size_t n) {
  const auto* w = static_cast<const uint64_t*>(p);
  for (size_t i = 0; i < n / 8; ++i)
    if (w[i]) return false;
  return true;
}

bool pwrite_all(int fd, const void* p, size_t n, off_t at) {
  const auto* b = static_cast<const uint8_t*>(p);
  while (n) {
    const ssize_t w = pwrite(fd, b, n, at);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return false;
    b += w, n -= static_cast<size_t>(w), at += w;
  }
  return true;
}

struct MapLine {
  uint64_t lo, hi, offset, inode;
  uint32_t prot;
  bool shared;
  std::string path;
  uint64_t rss_kb = 0, swap_kb = 0, anon_kb = 0;
};

std::vector<MapLine> read_smaps() {
  std::vector<MapLine> out;
  int fd = open("/proc/self/smaps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return out;
  std::string text;
  std::vector<char> buf(65536);
  for (ssize_t n; (n = read(fd, buf.data(), buf.size())) != 0;) {
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    text.append(buf.data(), static_cast<size_t>(n));
  }
  close(fd);
  size_t at = 0;
  while (at < text.size()) {
    size_t eol = text.find('\n', at);
    if (eol == std::string::npos) eol = text.size();
    const std::string line = text.substr(at, eol - at);
    at = eol + 1;
    MapLine m{};
    char perms[8] = {};
    unsigned long long lo, hi, off, inode;
    int path_at = 0;
    unsigned long long kb;
    if (!out.empty() && line.find('-') > line.find(':')) {  // a field of the mapping before
      if (sscanf(line.c_str(), "Rss: %llu kB", &kb) == 1) out.back().rss_kb = kb;
      else if (sscanf(line.c_str(), "Swap: %llu kB", &kb) == 1) out.back().swap_kb = kb;
      else if (sscanf(line.c_str(), "Anonymous: %llu kB", &kb) == 1) out.back().anon_kb = kb;
      continue;
    }
    if (sscanf(line.c_str(), "%llx-%llx %7s %llx %*s %llu %n", &lo, &hi, perms, &off, &inode, &path_at) < 5) continue;
    m.lo = lo, m.hi = hi, m.offset = off, m.inode = inode;
    m.prot = (perms[0] == 'r' ? PROT_READ : 0) | (perms[1] == 'w' ? PROT_WRITE : 0) | (perms[2] == 'x' ? PROT_EXEC : 0);
    m.shared = perms[3] == 's';
    if (path_at > 0 && static_cast<size_t>(path_at) < line.size()) m.path = line.substr(static_cast<size_t>(path_at));
    out.push_back(std::move(m));
  }
  return out;
}

}  // namespace

void drop(Image& img) {
  for (int fd : img.memfds)
    if (fd >= 0) close(fd);
  img = Image{};
}

bool take(Image& img, char* why, size_t why_len) {
  drop(img);
  const uint64_t ps = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
  vm::Range written[512];
  int nwritten = 0;
  if (!vm::ro_cache_writes(written, 512, &nwritten)) {
    snprintf(why, why_len, "wrote to too many places in the shared cache");
    return false;
  }
  const int patch = new_memfd("ikernel-swap-patch");
  if (patch < 0) {
    snprintf(why, why_len, "no memfd (errno %d)", errno);
    return false;
  }
  img.memfds.push_back(patch);
  uint64_t patch_at = 0;
  std::vector<uint8_t> resident;
  std::vector<uint8_t> file_page(ps);
  std::map<uint64_t, int32_t> twice_by_inode;
  auto fail = [&](const char* fmt, const auto&... a) {
    snprintf(why, why_len, fmt, a...);
    drop(img);
    return false;
  };
  auto path_index = [&](const std::string& p) {
    for (size_t i = 0; i < img.paths.size(); ++i)
      if (img.paths[i] == p) return static_cast<int32_t>(i);
    img.paths.push_back(p);
    return static_cast<int32_t>(img.paths.size() - 1);
  };
  for (const MapLine& m : read_smaps()) {
    if (!vm::in_guest(m.lo)) continue;
    const uint64_t hi = std::min(m.hi, vm::guest_hi());
    if (vm::overlaps_host_hole(m.lo, hi - m.lo)) continue;  // the host's ([vdso] on some kernels)
    Region r{};
    r.lo = m.lo, r.hi = hi, r.offset = m.offset, r.inode = m.inode, r.prot = m.prot;
    r.memfd = r.path = -1;
    r.hash = kFnvBasis;
    std::vector<uint32_t> pages;
    const bool anon_path = m.path.empty() || m.path[0] == '[';
    if (m.path.find("ikernel-commpage") != std::string::npos) {
      r.kind = Kind::kCommpage;
    } else if (m.shared && m.path.find("ikernel-twice") == std::string::npos) {
      // A file another process may map too: what it holds stays in the file. IOSurface's files
      // are freed by a collector that looks only at running processes; memobj's too, which a
      // restore deals with (launchd's process holds them meanwhile).
      const size_t slash = m.path.rfind('/');
      const std::string base = slash == std::string::npos ? m.path : m.path.substr(slash + 1);
      if (anon_path || m.path.find(" (deleted)") != std::string::npos || m.path.rfind("/memfd:", 0) == 0 ||
          base.rfind("ios-", 0) == 0)
        return fail("maps shared memory (%s)", anon_path ? "anonymous" : m.path.c_str());
      r.kind = Kind::kShared;
      r.path = path_index(m.path);
    } else if (m.shared) {
      if (hi - m.lo > kTwiceMax) return fail("a mapped-twice region of %llu MB", (unsigned long long)((hi - m.lo) >> 20));
      r.kind = Kind::kTwice;
      auto it = twice_by_inode.find(m.inode);
      if (it == twice_by_inode.end()) {
        const int fd = new_memfd("ikernel-twice");
        if (fd < 0) return fail("no memfd (errno %d)", errno);
        img.memfds.push_back(fd);
        it = twice_by_inode.emplace(m.inode, static_cast<int32_t>(img.memfds.size() - 1)).first;
      }
      r.memfd = it->second;
      const int fd = img.memfds[static_cast<size_t>(r.memfd)];
      struct stat st;
      if (fstat(fd, &st) == 0 && static_cast<uint64_t>(st.st_size) < m.offset + (hi - m.lo) &&
          ftruncate(fd, static_cast<off_t>(m.offset + (hi - m.lo))) != 0)
        return fail("memfd size (errno %d)", errno);
      if (!(m.prot & PROT_READ)) return fail("an unreadable mapped-twice region at %#llx", (unsigned long long)m.lo);
      if (!pwrite_all(fd, reinterpret_cast<const void*>(m.lo), hi - m.lo, static_cast<off_t>(m.offset)))
        return fail("copy of a mapped-twice region (errno %d)", errno);
      r.hash = fnv(r.hash, reinterpret_cast<const void*>(m.lo), hi - m.lo);
    } else if (m.prot == 0) {
      r.kind = Kind::kReserved;
    } else {
      const bool cache = !anon_path && vm::in_ro_cache(m.lo, hi - m.lo);
      r.kind = cache ? Kind::kCache : anon_path ? Kind::kAnon : Kind::kFile;
      if (r.kind == Kind::kFile) {
        if (m.path.find(" (deleted)") != std::string::npos || m.path.rfind("/memfd:", 0) == 0)
          return fail("maps a file it cannot open again (%s)", m.path.c_str());
        r.path = path_index(m.path);
      }
      if (!(m.prot & PROT_READ) && m.rss_kb + m.swap_kb)
        return fail("an unreadable mapping in use at %#llx", (unsigned long long)m.lo);
      const uint64_t n = (hi - m.lo) / ps;
      auto page_at = [&](uint64_t i) { return reinterpret_cast<const void*>(m.lo + i * ps); };
      if (r.kind == Kind::kCache) {
        for (int k = 0; k < nwritten; ++k) {
          const uint64_t a = std::max(written[k].lo, m.lo), b = std::min(written[k].hi, hi);
          for (uint64_t at = a; at < b; at += ps) pages.push_back(static_cast<uint32_t>((at - m.lo) / ps));
        }
        std::sort(pages.begin(), pages.end());
      } else if (r.kind == Kind::kAnon && m.rss_kb + m.swap_kb) {
        // With nothing swapped out, a page that is not resident was never touched: zero.
        bool scan_all = m.swap_kb != 0;
        if (!scan_all) {
          resident.assign(n, 0);
          scan_all = mincore(reinterpret_cast<void*>(m.lo), hi - m.lo, resident.data()) != 0;
        }
        for (uint64_t i = 0; i < n; ++i)
          if ((scan_all || (resident[i] & 1)) && !all_zero(page_at(i), ps)) pages.push_back(static_cast<uint32_t>(i));
      } else if (r.kind == Kind::kFile && (m.prot & PROT_READ)) {
        // Every page is compared, whatever smaps says: on HongMeng it showed no private pages
        // for mappings with changed ones (a restored process found the cache's writable data
        // as the file has it).
        const int f = open(m.path.c_str(), O_RDONLY | O_CLOEXEC);
        if (f < 0) return fail("cannot open %s again (errno %d)", m.path.c_str(), errno);
        struct stat st;
        const uint64_t fsize = fstat(f, &st) == 0 ? static_cast<uint64_t>(st.st_size) : 0;
        for (uint64_t i = 0; i < n; ++i) {
          const uint64_t at = m.offset + i * ps;
          if (at >= fsize) break;  // past the end of the file: touching it raises SIGBUS
          const ssize_t got = at < fsize ? pread(f, file_page.data(), ps, static_cast<off_t>(at)) : 0;
          if (got < static_cast<ssize_t>(ps)) memset(file_page.data() + std::max<ssize_t>(got, 0), 0, ps - std::max<ssize_t>(got, 0));
          if (memcmp(page_at(i), file_page.data(), ps) != 0) pages.push_back(static_cast<uint32_t>(i));
        }
        close(f);
        if (!pages.empty() && !(m.anon_kb + m.swap_kb)) {
          ++img.unreported;
          img.unreported_pages += pages.size();
        }
      }
      if (!pages.empty() && !(m.prot & PROT_READ)) return fail("an unreadable mapping at %#llx", (unsigned long long)m.lo);
      if (!pages.empty()) {
        if (r.kind == Kind::kAnon) {
          const int fd = new_memfd("ikernel-swap-anon");
          if (fd < 0) return fail("no memfd (errno %d)", errno);
          img.memfds.push_back(fd);
          r.memfd = static_cast<int32_t>(img.memfds.size() - 1);
          if (ftruncate(fd, static_cast<off_t>(hi - m.lo)) != 0) return fail("memfd size (errno %d)", errno);
          for (size_t i = 0; i < pages.size();) {  // runs of pages, written in place
            size_t j = i + 1;
            while (j < pages.size() && pages[j] == pages[j - 1] + 1) ++j;
            const uint64_t at = static_cast<uint64_t>(pages[i]) * ps, len = (j - i) * ps;
            if (!pwrite_all(fd, reinterpret_cast<const void*>(m.lo + at), len, static_cast<off_t>(at)))
              return fail("copy of anonymous memory (errno %d)", errno);
            i = j;
          }
        } else {
          r.patch_at = patch_at;
          for (uint32_t pg : pages) {
            if (!pwrite_all(patch, reinterpret_cast<const void*>(m.lo + pg * ps), ps, static_cast<off_t>(patch_at)))
              return fail("copy of changed pages (errno %d)", errno);
            patch_at += ps;
          }
        }
        for (uint32_t pg : pages) r.hash = fnv(r.hash, reinterpret_cast<const void*>(m.lo + pg * ps), ps);
        r.npages = static_cast<uint32_t>(pages.size());
        img.pages += pages.size();
        img.bytes += pages.size() * ps;
      }
    }
    switch (r.kind) {
      case Kind::kAnon: ++img.anon; break;
      case Kind::kFile: ++img.file; break;
      case Kind::kCache: ++img.cache; break;
      case Kind::kTwice: ++img.twice; break;
      case Kind::kReserved: ++img.reserved; break;
      case Kind::kShared: ++img.shared; break;
      case Kind::kCommpage: break;
    }
    img.table.push_back(r);
    img.lists.push_back(std::move(pages));
  }
  img.regions = img.table.size();

  swaprec::Writer w;
  w.begin(swaprec::tag("MEMR"));
  w.put(ps);
  w.put(static_cast<uint32_t>(img.paths.size()));
  for (const std::string& p : img.paths) {
    w.put(static_cast<uint32_t>(p.size()));
    w.put(p.data(), p.size());
  }
  w.put(static_cast<uint32_t>(img.table.size()));
  for (size_t i = 0; i < img.table.size(); ++i) {
    w.put(img.table[i]);
    w.put(img.lists[i].data(), img.lists[i].size() * sizeof(uint32_t));
  }
  w.put(static_cast<uint32_t>(img.memfds.size()));
  w.end();
  img.memr = w.bytes();
  return true;
}

bool parse(const uint8_t* rec, size_t n, Image& img, uint32_t* memfds) {
  img.table.clear(), img.lists.clear(), img.paths.clear();
  swaprec::Reader r(rec, n);
  uint64_t ps;
  uint32_t npaths, nregions;
  if (!r.open(swaprec::tag("MEMR")) || !r.get(ps) || ps != static_cast<uint64_t>(sysconf(_SC_PAGESIZE)) ||
      !r.get(npaths) || npaths > 65536)
    return false;
  for (uint32_t i = 0; i < npaths; ++i) {
    uint32_t len;
    if (!r.get(len) || len > 4096) return false;
    std::string p(len, '\0');
    if (!r.get(p.data(), len)) return false;
    img.paths.push_back(std::move(p));
  }
  if (!r.get(nregions) || nregions > 65536) return false;
  for (uint32_t i = 0; i < nregions; ++i) {
    Region g;
    if (!r.get(g) || g.hi <= g.lo || (g.hi - g.lo) / ps < g.npages ||
        (g.path >= 0 && static_cast<uint32_t>(g.path) >= npaths))
      return false;
    std::vector<uint32_t> pages(g.npages);
    if (!r.get(pages.data(), pages.size() * sizeof(uint32_t))) return false;
    img.table.push_back(g);
    img.lists.push_back(std::move(pages));
  }
  img.regions = img.table.size();
  return r.get(*memfds);
}

size_t check(const Image& img, char* first_bad, size_t len) {
  const uint64_t ps = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
  size_t bad = 0;
  for (size_t i = 0; i < img.table.size(); ++i) {
    const Region& r = img.table[i];
    uint64_t h = kFnvBasis;
    if (r.kind == Kind::kTwice) {
      h = fnv(h, reinterpret_cast<const void*>(r.lo), r.hi - r.lo);
    } else if (r.kind == Kind::kAnon || r.kind == Kind::kFile || (r.kind == Kind::kCache && r.npages)) {
      for (uint32_t pg : img.lists[i]) h = fnv(h, reinterpret_cast<const void*>(r.lo + pg * ps), ps);
    } else {
      continue;
    }
    if (h != r.hash && !bad++)
      snprintf(first_bad, len, "%#llx-%#llx (kind %d)", (unsigned long long)r.lo, (unsigned long long)r.hi,
               static_cast<int>(r.kind));
  }
  return bad;
}

}  // namespace idroid::swapout
