// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace idroid::compat {

// Runs a fork-isolated suite of Linux kernel, ARM64 ISA, VM, IPC, and filesystem
// capability probes, writing a structured plain-text report to stdout.
// Safe to run inside restricted Android containers (such as HarmonyOS NEXT DroiTong):
// every syscall or instruction that could trigger SIGSYS/SIGILL/SIGSEGV executes inside
// a short-lived child process so the caller is never terminated.
//
// `scratch_dir`: optional writable directory for filesystem/xattr/Unix-socket tests
// (falls back to the current working directory if null or empty).
// Returns 0 on completion.
int run_host_probe(const char* scratch_dir);

}  // namespace idroid::compat
