// SPDX-License-Identifier: GPL-3.0-or-later

//go:build linux && arm64 && cgo

package main

/*
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef PR_PAC_SET_ENABLED_KEYS
#define PR_PAC_SET_ENABLED_KEYS 60
#endif

// Probes in a short-lived child whether hardware Address PAuth can be used with
// keys disabled (i.e., `pacia` executes AND PR_PAC_SET_ENABLED_KEYS succeeds).
// Returns 0 when Address PAuth is absent OR keys cannot be disabled (e.g., Kirin
// 9020 FEAT_FPAC under HarmonyOS NEXT / DroiTong), signalling fwprep to set NoPauth.
static int probe_address_pauth_c(void) {
  pid_t pid = fork();
  if (pid < 0) return 1;  // conservative: leave AT_HWCAP decision unchanged
  if (pid == 0) {
    if (prctl(PR_PAC_SET_ENABLED_KEYS, 0, 0, 0, 0) != 0) _exit(1);
    uint64_t v = 0x12340000ull, m = 0x5678ull;
    __asm__ volatile(".arch armv8.3-a\n pacia %0, %1" : "+r"(v) : "r"(m));
    _exit(0);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 1 : 0;
}
*/
import "C"

func probeAddressPauth() bool {
	return C.probe_address_pauth_c() != 0
}
