// SPDX-License-Identifier: GPL-3.0-or-later

// Where the shared cache's code has instructions ikernel rewrites as it maps the cache, kept in a
// file from one boot to the next. A host without seccomp traps needs every `svc #0x80` of the
// cache's libraries found, which means reading gigabytes of code from storage at each boot. What
// the scan found stays true as long as the files and the scan are the same: Key says of which
// files, and by which ikernel. Nothing of the guest's process here, so that
// tests/host/codesitestest.cpp runs the same code.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace idroid::code_sites {

struct Word {
  uint64_t addr;
  uint32_t was, now;  // the instruction there, and what takes its place
};

struct Sites {
  std::vector<Word> words;
  // `svc #0x80` instructions that get a trampoline, image by image: groups[i] of them are the
  // i-th image's. Trampolines are placed anew at each boot.
  std::vector<uint64_t> svc;
  std::vector<uint32_t> groups;
};

// What the sites were found in and by. Any difference, and they are not used: a missed `svc`
// would run as a system call of the host's.
struct Key {
  uint8_t uuid[16] = {};
  uint64_t files = 0;    // of the cache's files and fwprep's word lists: add_file() of each
  uint64_t scanner = 0;  // of the ikernel that scanned: add_file() of its own binary
  uint64_t mode = 0;     // which instructions were looked for
};

// Mixes a file's name, size, inode and times into *sum. Not its device, whose number a restart of
// the host may change. The order of the calls does not matter (a directory's is not fixed). False
// if the file cannot be looked at.
bool add_file(uint64_t* sum, const char* path);

// Writes the list to `path` in one step (a reader sees the old file or the whole new one).
bool save(const char* path, const Key& key, const Sites& sites);

// Reads a list back. False, with *why set and *out empty, unless it is whole and `key`'s.
bool load(const char* path, const Key& key, Sites* out, const char** why);

}  // namespace idroid::code_sites
