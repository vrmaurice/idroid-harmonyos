// SPDX-License-Identifier: GPL-3.0-or-later

#include "code_sites.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace idroid::code_sites {

namespace {

struct Header {
  char magic[8];
  uint64_t sum;  // of everything after it, the header's rest included
  Key key;
  uint32_t nwords, nsvc, ngroups, pad;
};
constexpr char kMagic[8] = {'i', 'D', 's', 'i', 't', 'e', 's', '1'};
constexpr uint32_t kMost = 4u << 20;  // of each kind: far more than a cache has
static_assert(sizeof(Word) == 16 && sizeof(Key) == 40 && sizeof(Header) == 72);

constexpr uint64_t kFnvStart = 0xcbf29ce484222325ull;

// FNV-1a, 64 bits.
uint64_t mix(uint64_t h, const void* data, size_t n) {
  const auto* p = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
  return h;
}

uint64_t sum_of(const Header& h, const void* words, const void* svc, const void* groups) {
  constexpr size_t kAfter = offsetof(Header, key);
  uint64_t s = mix(kFnvStart, reinterpret_cast<const uint8_t*>(&h) + kAfter, sizeof h - kAfter);
  s = mix(s, words, h.nwords * sizeof(Word));
  s = mix(s, svc, h.nsvc * sizeof(uint64_t));
  return mix(s, groups, h.ngroups * sizeof(uint32_t));
}

bool write_all(int fd, const void* data, size_t n) {
  const auto* p = static_cast<const uint8_t*>(data);
  while (n) {
    const ssize_t r = write(fd, p, n);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    p += r, n -= static_cast<size_t>(r);
  }
  return true;
}

bool read_all(int fd, void* data, size_t n) {
  auto* p = static_cast<uint8_t*>(data);
  while (n) {
    const ssize_t r = read(fd, p, n);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    p += r, n -= static_cast<size_t>(r);
  }
  return true;
}

}  // namespace

bool add_file(uint64_t* sum, const char* path) {
  struct stat st;
  if (stat(path, &st) != 0) return false;
#ifdef __APPLE__
  const timespec m = st.st_mtimespec, c = st.st_ctimespec;
#else
  const timespec m = st.st_mtim, c = st.st_ctim;
#endif
  const char* base = strrchr(path, '/');
  base = base ? base + 1 : path;
  const uint64_t facts[] = {static_cast<uint64_t>(st.st_ino),  static_cast<uint64_t>(st.st_size),
                            static_cast<uint64_t>(m.tv_sec),   static_cast<uint64_t>(m.tv_nsec),
                            static_cast<uint64_t>(c.tv_sec),   static_cast<uint64_t>(c.tv_nsec)};
  *sum += mix(mix(kFnvStart, base, strlen(base) + 1), facts, sizeof facts);
  return true;
}

bool save(const char* path, const Key& key, const Sites& sites) {
  if (sites.words.size() > kMost || sites.svc.size() > kMost || sites.groups.size() > kMost) return false;
  Header h{};
  memcpy(h.magic, kMagic, sizeof h.magic);
  h.key = key;
  h.nwords = static_cast<uint32_t>(sites.words.size());
  h.nsvc = static_cast<uint32_t>(sites.svc.size());
  h.ngroups = static_cast<uint32_t>(sites.groups.size());
  h.sum = sum_of(h, sites.words.data(), sites.svc.data(), sites.groups.data());
  char tmp[4200];
  if (snprintf(tmp, sizeof tmp, "%s.%d", path, static_cast<int>(getpid())) >= static_cast<int>(sizeof tmp)) return false;
  const int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) return false;
  bool ok = write_all(fd, &h, sizeof h) && write_all(fd, sites.words.data(), h.nwords * sizeof(Word)) &&
            write_all(fd, sites.svc.data(), h.nsvc * sizeof(uint64_t)) &&
            write_all(fd, sites.groups.data(), h.ngroups * sizeof(uint32_t));
  ok = close(fd) == 0 && ok;
  ok = ok && rename(tmp, path) == 0;
  if (!ok) unlink(tmp);
  return ok;
}

bool load(const char* path, const Key& key, Sites* out, const char** why) {
  *out = Sites{};
  *why = "none yet";
  const int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  *why = "damaged";
  Header h;
  struct stat st;
  bool ok = fstat(fd, &st) == 0 && read_all(fd, &h, sizeof h) && memcmp(h.magic, kMagic, sizeof kMagic) == 0 &&
            h.nwords <= kMost && h.nsvc <= kMost && h.ngroups <= kMost &&
            static_cast<uint64_t>(st.st_size) == sizeof h + h.nwords * sizeof(Word) + h.nsvc * sizeof(uint64_t) +
                                                     h.ngroups * sizeof(uint32_t);
  if (ok && memcmp(&h.key, &key, sizeof key) != 0) {
    *why = "of other cache files, or by another ikernel";
    ok = false;
  }
  Sites s;
  if (ok) {
    s.words.resize(h.nwords);
    s.svc.resize(h.nsvc);
    s.groups.resize(h.ngroups);
    ok = read_all(fd, s.words.data(), h.nwords * sizeof(Word)) &&
         read_all(fd, s.svc.data(), h.nsvc * sizeof(uint64_t)) &&
         read_all(fd, s.groups.data(), h.ngroups * sizeof(uint32_t)) &&
         h.sum == sum_of(h, s.words.data(), s.svc.data(), s.groups.data());
  }
  close(fd);
  uint64_t grouped = 0;
  for (const uint32_t n : s.groups) {
    if (n == 0) ok = false;
    grouped += n;
  }
  if (!ok || grouped != s.svc.size()) return false;
  *out = static_cast<Sites&&>(s);
  *why = nullptr;
  return true;
}

}  // namespace idroid::code_sites
