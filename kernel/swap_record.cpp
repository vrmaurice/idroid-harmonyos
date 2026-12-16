// SPDX-License-Identifier: GPL-3.0-or-later

#include "swap_record.h"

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

}  // namespace swaprec

bool swap_round_trip_all() {
  swaprec::Writer w;
  swaprec::RoundTrip r[] = {
      threads_context_round_trip(w), signals_swap_round_trip(w), threads::swap_round_trip(w),
      kevent::swap_round_trip(w),    ipc::swap_round_trip(w),     trap::bsd_swap_round_trip(w),
      thread_locals_round_trip(w),   iokit::swap_round_trip(w),   memobj::swap_round_trip(w),
      iosurface::swap_round_trip(w), vm::swap_round_trip(w),      loader::swap_round_trip(w),
      trap::net_swap_round_trip(w),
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
