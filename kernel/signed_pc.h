// SPDX-License-Identifier: GPL-3.0-or-later

// Threads the host leaves spinning on a branch to a signed pointer.
//
// A plain branch to a pointer that carries a PAC faults on the fetch, and the fault handler
// resumes at the stripped address (signals.cpp, "branches to signed pointers"). That needs
// the host to deliver the fault. HarmonyOS's kernel does not where the signature's bits
// 48-54 happen to be 0 (1 pointer in 128): it looks the address up without its top byte,
// finds the page mapped and executable, counts a minor fault and returns to the same pc,
// which faults again, for good. A signature depends on the pointer and the process's keys, and
// guest processes are forks with the same keys: in a boot where one of corecrypto's signed
// pointers comes out so, every process that branches to it stops there, launchd first.
//
// Any other signal is still delivered to such a thread, and its handler sees the pc. So
// launchd's process looks once a second at how much CPU time each guest process has had, which
// costs the processes themselves nothing. Of one that was busy it counts the minor faults over
// 20 ms, and if they come at a rate nothing else keeps up, it sends the process's running
// threads a signal that does nothing elsewhere.

#pragma once

#include <cstddef>
#include <cstdint>

namespace idroid::signed_pc {

inline constexpr uint64_t kAddress = 0x0000007FFFFFFFFFull;  // what a guest address may hold

// Whether `pc` is a guest address with nothing but a top byte on it: the shape whose fault the
// host may never deliver.
constexpr bool only_top_byte(uint64_t pc) {
  return (pc >> 56) != 0 && (pc & 0x00FFFFFFFFFFFFFFull) == (pc & kAddress);
}

// The CPU time a process has had so far; false where there is no such process.
bool cpu_time(int32_t pid, int64_t* out);
// Field `number` (4 and up, as proc(5) counts them) of a /proc/PID/stat line; false if there is none.
bool stat_field(const char* stat, int number, uint64_t* out);
// Of a /proc/PID/task/TID/status: whether the thread runs and takes signal `sig`.
bool runs_and_takes(const char* status, int sig);

// Faults a second above which a process is sent the signal. A spinning thread takes about
// 136,000; a process that only maps much memory and passes this gets a signal that does nothing.
inline constexpr uint64_t kFaultRate = 10000;
// A process is busy with a quarter of a core (a spinning thread shares it with others).
inline constexpr int64_t kBusyPart = 4;

class Watch {
 public:
  // One look at these processes, at `now_ns`: sends `sig` to the running threads of those that
  // were busy since the last look and take faults faster than kFaultRate. Returns how many
  // threads it was sent to.
  int look(const int32_t* pids, int n, int64_t now_ns, int sig);

 private:
  static constexpr int kMax = 128;
  struct Seen {
    int32_t pid;
    int64_t count;  // CPU time in ns; of a busy one, its faults
  };
  Seen seen_[kMax];
  int nseen_ = 0;
  int64_t at_ns_ = 0;  // (the host's start: nothing is busy at the first look)
};

// Before the first fork: what the processes share. Then, in launchd's process, the thread that
// looks (its first look after `delay_s`).
void init();
void start_watch(int delay_s);
// A thread was found at such a pc and resumed (from the signal handler).
void rescued();

// --test-signed-pc ADDR[:S], for tests of all this: new pointer keys until the signature of ADDR
// (key A, modifier 0) has the shape above. Before the first thread. `argv`: this program's, which
// is started again for new keys where the host has no call for them.
bool pick_keys(uint64_t addr, char** argv);
// What a branch to a mapped function does with `tag` in the pointer's upper bits. Installs signal
// handlers and may use a second: for a process of its own.
void try_branch(uint64_t tag, char* out, size_t n);
void log_branches();  // try_branch with each kind of tag, in children, to the log

}  // namespace idroid::signed_pc
