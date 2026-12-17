// SPDX-License-Identifier: GPL-3.0-or-later

// The swap record (docs/process-swapping-plan.md, phase 2): what a process keeps in its own
// memory rather than in the arena, written while all its threads stand still (signals.h,
// freeze_threads). A swap writes it before the process ends and the new process reads it
// back (phase 3). In place, each module's round trip writes its section, tears down what it
// wrote, rebuilds it from the section and writes it again: the two must agree, and the
// process must go on working, or the section leaves something out.
//
// Sections are a tag, a length and bytes; a module's section is its own to lay out. Both
// ends run the same ikernel, so structures go in as they are in memory.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

namespace idroid::swaprec {

constexpr uint32_t tag(const char (&s)[5]) {
  return static_cast<uint32_t>(s[0]) | static_cast<uint32_t>(s[1]) << 8 | static_cast<uint32_t>(s[2]) << 16 |
         static_cast<uint32_t>(s[3]) << 24;
}

class Writer {
 public:
  void begin(uint32_t tag);
  void end();
  void put(const void* p, size_t n);
  template <class T>
  void put(const T& v) {
    static_assert(std::is_trivially_copyable_v<T>);
    put(&v, sizeof v);
  }
  const std::vector<uint8_t>& bytes() const { return buf_; }
  size_t size() const { return buf_.size(); }

 private:
  std::vector<uint8_t> buf_;
  size_t open_ = SIZE_MAX;  // where the open section's length goes
};

class Reader {
 public:
  Reader(const uint8_t* p, size_t n) : p_(p), n_(n) {}
  explicit Reader(const std::vector<uint8_t>& b) : Reader(b.data(), b.size()) {}
  // Goes to the section `tag` (the first one); false when there is none.
  bool open(uint32_t tag);
  bool get(void* p, size_t n);
  template <class T>
  bool get(T& v) {
    static_assert(std::is_trivially_copyable_v<T>);
    return get(&v, sizeof v);
  }
  size_t left() const { return end_ - at_; }

 private:
  const uint8_t* p_;
  size_t n_;
  size_t at_ = 0, end_ = 0;
};

// A module's round trip: under its own lock, writes its section to `w`, tears down, rebuilds
// from that section and compares a second writing with the first. False when they differ
// (`why` says where).
struct RoundTrip {
  const char* name;
  bool ok;
  size_t bytes;
  char why[96];
};

// A static of ikernel's that is process state and is copied as bytes (the STAT section): a
// counter, a limit, a small table. Registered at namespace scope, never in a function, so
// that every process, launchd's (which restores) among them, has the same list.
struct Static {
  const char* name;
  void* p;
  size_t n;
  size_t (*used)();  // the bytes in use, from the start; null: all n
  Static* next;
  Static(const char* name, void* p, size_t n, size_t (*used)() = nullptr);
};
inline Static* g_statics = nullptr;

RoundTrip statics_round_trip(Writer& w);

// The two halves of a module's round trip, for a real swap (phase 3). swap_save writes the
// module's section under its lock; false (with `why`) where the process cannot be swapped.
// swap_load takes the whole record, opens its own section, and under its lock tears down the
// module's process-local state and rebuilds it from the section, replacing the live state (the
// process loading it runs none of the module's work yet). It touches nothing in the arena.
// False (with `why`) when the section is missing or unreadable.
#define IDROID_SWAP_HALVES                                     \
  bool swap_save(::idroid::swaprec::Writer& w, char* why, size_t len); \
  bool swap_load(const uint8_t* rec, size_t n, char* why, size_t len);
IDROID_SWAP_HALVES

}  // namespace idroid::swaprec

namespace idroid {
// swap_resume: in a restored process (swap_in.cpp), once its sections are loaded, starts again
// the helper threads the record says the process had.
namespace kevent { IDROID_SWAP_HALVES void swap_resume(); }
namespace ipc { IDROID_SWAP_HALVES void swap_resume(); }
namespace iokit { IDROID_SWAP_HALVES }
namespace battery { IDROID_SWAP_HALVES void swap_resume(); }
namespace wifi { IDROID_SWAP_HALVES void swap_resume(); }
namespace memobj { IDROID_SWAP_HALVES }
namespace iosurface { IDROID_SWAP_HALVES }
namespace vm { IDROID_SWAP_HALVES }
namespace loader { IDROID_SWAP_HALVES }
namespace threads { IDROID_SWAP_HALVES void swap_resume(); }
namespace trap {
namespace bsd_swap { IDROID_SWAP_HALVES }  // BSDS (bsd.cpp)
namespace net_swap { IDROID_SWAP_HALVES }  // NETS (bsd_net.cpp)
}  // namespace trap
namespace kevent { swaprec::RoundTrip swap_round_trip(swaprec::Writer& w); }
namespace ipc { swaprec::RoundTrip swap_round_trip(swaprec::Writer& w); }
namespace iokit { swaprec::RoundTrip swap_round_trip(swaprec::Writer& w); }
namespace battery { swaprec::RoundTrip swap_round_trip(swaprec::Writer& w); }
namespace wifi { swaprec::RoundTrip swap_round_trip(swaprec::Writer& w); }
namespace memobj { swaprec::RoundTrip swap_round_trip(swaprec::Writer& w); }
namespace iosurface { swaprec::RoundTrip swap_round_trip(swaprec::Writer& w); }
namespace vm { swaprec::RoundTrip swap_round_trip(swaprec::Writer& w); }
namespace loader { swaprec::RoundTrip swap_round_trip(swaprec::Writer& w); }
namespace threads { swaprec::RoundTrip swap_round_trip(swaprec::Writer& w); }
namespace trap {
swaprec::RoundTrip bsd_swap_round_trip(swaprec::Writer& w);
swaprec::RoundTrip net_swap_round_trip(swaprec::Writer& w);
}  // namespace trap
// Signal dispositions and pending signals (round trip), and the frozen threads' contexts: those
// are written, then every thread's registers are scrambled and put back from the record.
swaprec::RoundTrip signals_swap_round_trip(swaprec::Writer& w);
swaprec::RoundTrip threads_context_round_trip(swaprec::Writer& w);
// Each frozen thread's thread_local state and the process's working directory.
swaprec::RoundTrip thread_locals_round_trip(swaprec::Writer& w);

// Every module's round trip, in order; logs a line for the process. False when one failed.
// Refuses a swap while the process holds what only its host process can: a GPU context,
// fileports, POSIX locks, an armed itimer, asynchronous I/O, host-link clients.
swaprec::RoundTrip swap_eligibility_round_trip(swaprec::Writer& w);
bool swap_round_trip_all();
}  // namespace idroid
