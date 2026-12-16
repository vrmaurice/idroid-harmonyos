// SPDX-License-Identifier: GPL-3.0-or-later

// The swap census (docs/process-swapping-plan.md, phase 0): one log line per process in the
// stack dump (kDumpSignal) saying what the process holds that a swap would have to save,
// hand over or rule out: its private memory, its fds, and the kernel objects it keeps in
// its own memory rather than in the arena. Read with racy, lock-free looks: a measurement,
// taken from a signal handler, never a decision.

#pragma once

#include <cstddef>

namespace idroid {

struct Census {
  char buf[3072];
  size_t n = 0;
  void add(const char* key, long long value);
  void text(const char* key, const char* value);  // no spaces in value
};

// Each module adds its own counts.
namespace ipc { void census(Census& c); }
namespace kevent { void census(Census& c); }
namespace iokit { void census(Census& c); }
namespace gpu { void census(Census& c); }
namespace memobj { void census(Census& c); }
namespace fileport { void census(Census& c); }
void signals_census(Census& c);

// Logs "ikernel: swap census pid N (name): key=value ...". From the dump signal's handler.
void swap_census();

}  // namespace idroid
