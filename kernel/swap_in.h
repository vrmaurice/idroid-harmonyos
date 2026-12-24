// SPDX-License-Identifier: GPL-3.0-or-later
// Process swapping (docs/process-swapping-plan.md), phase 3: handing a frozen process to
// launchd's process, which forks a restore child that rebuilds it.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "swap_out.h"

namespace idroid::swapin {

// launchd's process, at start-up, before it spawns anything: the swapper thread and its
// request slot in the arena (every process inherits where it is).
void init();
// In fork_guest, both sides (every process keeps both ends: see swap_in.cpp).
void after_fork(bool child);

// In a frozen process (its drill thread): hands its descriptors, its memory (img) and its
// record to launchd's process, which forks a restore child that rebuilds the process, checks
// it against what was handed over, and answers. Nothing is taken over: the child exits and
// this process goes on. False where there was no answer; `text` says what happened.
bool dry_run(const swapout::Image& img, const std::vector<uint8_t>& record, char* text, size_t len);

// A real swap (the same handover): launchd's process holds everything, this process exits
// silently, and a restore child takes its place when something wants it (a message, a signal,
// readable data, its next timer). Returns only where the process stays (`text` says why).
// `frozen_ns`: when its threads began to stop (CLOCK_MONOTONIC); a message that came since is unread.
bool swap_out(const swapout::Image& img, const std::vector<uint8_t>& record, int64_t frozen_ns, char* text, size_t len);
// Whether there is a swapper (launchd's process started one), and a nudge for it: something a
// swapped-out process waits for has happened.
bool available();
void wake_swapper();

// The process's record for a swap: every module's section, the guest-signal sections and the
// memory table. False (with `why`) where a module cannot be swapped.
bool build_record(const swapout::Image& img, std::vector<uint8_t>& out, char* why, size_t len);

}  // namespace idroid::swapin
