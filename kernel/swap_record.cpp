// SPDX-License-Identifier: GPL-3.0-or-later

#include "swap_record.h"

#include <algorithm>

#include <cstdio>

#include "log.h"
#include "proc.h"

namespace idroid {

extern char g_exe_path[1024];

namespace swaprec {

void Writer::begin(uint32_t t) {
  put(t);
  open_ = buf_.size();
  put(uint32_t{0});
}

void Writer::end() {
  const uint32_t len = static_cast<uint32_t>(buf_.size() - open_ - 4);
  memcpy(buf_.data() + open_, &len, 4);
  open_ = SIZE_MAX;
}

void Writer::put(const void* p, size_t n) {
  const auto* b = static_cast<const uint8_t*>(p);
  buf_.insert(buf_.end(), b, b + n);
}

bool Reader::open(uint32_t t) {
  for (size_t at = 0; at + 8 <= n_;) {
    uint32_t have, len;
    memcpy(&have, p_ + at, 4);
    memcpy(&len, p_ + at + 4, 4);
    if (at + 8 + len > n_) return false;
    if (have == t) {
      at_ = at + 8;
      end_ = at_ + len;
      return true;
    }
    at += 8 + len;
  }
  return false;
}

bool Reader::get(void* p, size_t n) {
  if (end_ - at_ < n) return false;
  memcpy(p, p_ + at_, n);
  at_ += n;
  return true;
}

Static::Static(const char* name_, void* p_, size_t n_, size_t (*used_)())
    : name(name_), p(p_), n(n_), used(used_), next(g_statics) {
  g_statics = this;
}

namespace {

void statics_save(Writer& w) {
  w.begin(tag("STAT"));
  for (const Static* s = g_statics; s; s = s->next) {
    const size_t u = s->used ? std::min(s->used(), s->n) : s->n;
    const uint32_t len = static_cast<uint32_t>(strlen(s->name));
    w.put(len);
    w.put(s->name, len);
    w.put(static_cast<uint64_t>(u));
    w.put(s->p, u);
  }
  w.end();
}

// Tears down what the record holds of each static, by name, then puts it back.
bool statics_load(const uint8_t* rec, size_t size, char* why, size_t len) {
  {
    Reader r(rec, size);
    r.open(tag("STAT"));
    uint32_t n;
    while (r.get(n)) {
      char name[96];
      uint64_t u;
      if (n >= sizeof name || !r.get(name, n) || !r.get(u)) break;
      name[n] = 0;
      Static* s = g_statics;
      while (s && strcmp(s->name, name) != 0) s = s->next;
      if (!s || u > s->n) break;
      memset(s->p, 0, u);
      std::vector<uint8_t> skip(u);
      r.get(skip.data(), u);
    }
  }
  Reader r(rec, size);
  if (!r.open(tag("STAT"))) {
    snprintf(why, len, "unreadable");
    return false;
  }
  uint32_t n;
  while (r.get(n)) {
    char name[96];
    uint64_t u;
    if (n >= sizeof name || !r.get(name, n) || !r.get(u)) {
      snprintf(why, len, "unreadable");
      return false;
    }
    name[n] = 0;
    Static* s = g_statics;
    while (s && strcmp(s->name, name) != 0) s = s->next;
    if (!s || u > s->n || !r.get(s->p, u)) {
      snprintf(why, len, "no static %s here", name);
      return false;
    }
  }
  return true;
}

}  // namespace

bool swap_save(Writer& w, char* why, size_t len) {
  statics_save(w);
  return true;
}

bool swap_load(const uint8_t* rec, size_t n, char* why, size_t len) { return statics_load(rec, n, why, len); }

RoundTrip statics_round_trip(Writer& w) {
  RoundTrip t{"statics", false, 0, ""};
  const size_t at = w.size();
  statics_save(w);
  t.bytes = w.size() - at;
  std::vector<uint8_t> first(w.bytes().begin() + static_cast<long>(at), w.bytes().end());
  if (!statics_load(first.data(), first.size(), t.why, sizeof t.why)) return t;
  Writer again;
  statics_save(again);
  if (again.bytes() != first) {
    snprintf(t.why, sizeof t.why, "differs after rebuilding");
    return t;
  }
  t.ok = true;
  return t;
}

}  // namespace swaprec

bool swap_round_trip_all() {
  swaprec::Writer w;
  swaprec::RoundTrip r[] = {
      threads_context_round_trip(w), signals_swap_round_trip(w), threads::swap_round_trip(w),
      kevent::swap_round_trip(w),    ipc::swap_round_trip(w),     trap::bsd_swap_round_trip(w),
      thread_locals_round_trip(w),   iokit::swap_round_trip(w),   memobj::swap_round_trip(w),
      iosurface::swap_round_trip(w), vm::swap_round_trip(w),      loader::swap_round_trip(w),
      trap::net_swap_round_trip(w),  battery::swap_round_trip(w),  wifi::swap_round_trip(w),
      swaprec::statics_round_trip(w), swap_eligibility_round_trip(w),
  };
  char line[1024];
  int n = 0;
  bool ok = true;
  for (const auto& t : r) {
    ok = ok && t.ok;
    n += snprintf(line + n, sizeof line - n, " %s %zu%s%s%s", t.name, t.bytes, t.ok ? "" : " FAILED (",
                  t.ok ? "" : t.why, t.ok ? "" : ")");
    if (n >= static_cast<int>(sizeof line)) break;
  }
  logf("ikernel: swap record: pid %d (%s): %zu bytes, %s:%s", proc::self_pid(), g_exe_path, w.size(),
       ok ? "rebuilt" : "NOT rebuilt", line);
  return ok;
}

}  // namespace idroid
