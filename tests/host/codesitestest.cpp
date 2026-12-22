// SPDX-License-Identifier: GPL-3.0-or-later

// kernel/code_sites.cpp: a saved list comes back as it was, and only whole and for its own key.
#include "../../kernel/code_sites.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace idroid::code_sites;

static int g_failed = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); ++g_failed; } } while (0)

static std::string slurp(const std::string& p) {
  std::string s;
  if (FILE* f = fopen(p.c_str(), "rb")) {
    char b[4096];
    for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;) s.append(b, n);
    fclose(f);
  }
  return s;
}
static void put(const std::string& p, const std::string& s) {
  FILE* f = fopen(p.c_str(), "wb");
  if (!f) { perror(p.c_str()); exit(1); }
  fwrite(s.data(), 1, s.size(), f);
  fclose(f);
}

int main() {
  const char* t = getenv("TMPDIR");
  std::string dir = std::string(t && *t ? t : "/data/local/tmp") + "/codesites-XXXXXX";
  if (!mkdtemp(dir.data())) { perror("mkdtemp"); return 1; }
  const std::string path = dir + "/list", a = dir + "/cache.a", b = dir + "/cache.b";
  put(a, "aaaa");
  put(b, "bbbbbbbb");

  uint64_t ab = 0, ba = 0, only_a = 0;
  CHECK(add_file(&ab, a.c_str()) && add_file(&ab, b.c_str()));
  CHECK(add_file(&ba, b.c_str()) && add_file(&ba, a.c_str()));
  CHECK(add_file(&only_a, a.c_str()));
  CHECK(ab == ba && ab != only_a && ab != 0);
  CHECK(!add_file(&only_a, (dir + "/none").c_str()));

  Key key;
  for (int i = 0; i < 16; ++i) key.uuid[i] = static_cast<uint8_t>(i * 7);
  key.files = ab, key.scanner = 5, key.mode = 3;
  Sites s, got;
  for (uint32_t i = 0; i < 5000; ++i) s.words.push_back({0x180000000ull + i * 64, 0xD4001001u, i});
  for (uint32_t i = 0; i < 700; ++i) s.svc.push_back(0x190000000ull + i * 16);
  s.groups = {600, 100};

  const char* why = nullptr;
  CHECK(!load(path.c_str(), key, &got, &why) && !strcmp(why, "none yet"));
  CHECK(save(path.c_str(), key, s));
  CHECK(load(path.c_str(), key, &got, &why) && why == nullptr);
  CHECK(got.svc == s.svc && got.groups == s.groups && got.words.size() == s.words.size() &&
        memcmp(got.words.data(), s.words.data(), s.words.size() * sizeof(Word)) == 0);
  struct stat st;
  CHECK(stat(path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);

  // Any part of the key.
  for (int part = 0; part < 4; ++part) {
    Key other = key;
    if (part == 0) other.uuid[15] ^= 1;
    if (part == 1) ++other.files;
    if (part == 2) ++other.scanner;
    if (part == 3) ++other.mode;
    CHECK(!load(path.c_str(), other, &got, &why) && !strcmp(why, "of other cache files, or by another ikernel"));
    CHECK(got.words.empty() && got.svc.empty());
  }
  // A cache file written again in place, at the same size.
  usleep(20000);
  put(a, "AAAA");
  uint64_t rewritten = 0;
  CHECK(add_file(&rewritten, a.c_str()) && add_file(&rewritten, b.c_str()));
  CHECK(rewritten != ab);

  // A file cut short, too long, or with any one byte changed.
  const std::string whole = slurp(path);
  for (size_t n : {size_t{0}, size_t{8}, size_t{71}, size_t{72}, whole.size() / 2, whole.size() - 1}) {
    put(path, whole.substr(0, n));
    CHECK(!load(path.c_str(), key, &got, &why) && got.words.empty());
  }
  put(path, whole + "x");
  CHECK(!load(path.c_str(), key, &got, &why));
  for (size_t at = 0; at < whole.size(); at += at < 80 ? 1 : 997) {
    std::string bad = whole;
    bad[at] = static_cast<char>(bad[at] ^ 0x40);
    put(path, bad);
    CHECK(!load(path.c_str(), key, &got, &why) && got.words.empty() && got.svc.empty());
  }
  put(path, whole);
  CHECK(load(path.c_str(), key, &got, &why));

  // Groups that do not add up, and an empty list.
  s.groups = {600, 99};
  CHECK(save(path.c_str(), key, s) && !load(path.c_str(), key, &got, &why));
  s.groups = {600, 0, 100};
  CHECK(save(path.c_str(), key, s) && !load(path.c_str(), key, &got, &why));
  CHECK(save(path.c_str(), key, Sites{}) && load(path.c_str(), key, &got, &why) && got.words.empty());
  // Nowhere to write: said, and nothing left behind.
  CHECK(!save((dir + "/no/list").c_str(), key, s));

  unlink(path.c_str()), unlink(a.c_str()), unlink(b.c_str());
  CHECK(rmdir(dir.c_str()) == 0);  // (no temporary file left)
  if (!g_failed) printf("codesites OK\n");
  return g_failed != 0;
}
