// SPDX-License-Identifier: GPL-3.0-or-later
// Process swapping (docs/process-swapping-plan.md), phase 3: a frozen process's guest memory
// written into memfds, with a table that says how to map it back (the MEMR section).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace idroid::swapout {

enum class Kind : uint8_t {
  kReserved,  // PROT_NONE: mapped again as a reservation
  kAnon,      // private anonymous: its present pages, in a sparse memfd of its own
  kFile,      // private file mapping: the file again, then the pages this process changed
  kCache,     // the shared cache's read-only part: launchd's, then the pages this process changed
  kTwice,     // a "mapped twice" memfd (vm.cpp): one memfd for all its mappings
  kCommpage,  // installed again
  kShared,    // a shared file mapping (shm_open's files): the file mapped again by path
};

struct Region {
  uint64_t lo, hi, offset;  // offset: in the file, the memfd or the twice group's memfd
  uint64_t inode;
  uint32_t prot;  // PROT_*
  Kind kind;
  int32_t memfd;     // index into Image::memfds, or -1
  int32_t path;      // index into the path table, or -1
  uint32_t npages;   // pages saved (anon: in its memfd; file/cache: in the patch memfd)
  uint64_t patch_at;  // file/cache: where its pages start in the patch memfd
  uint64_t hash;     // FNV-1a of the saved pages, for checking a restore
};

struct Image {
  std::vector<int> memfds;    // memfds[0]: the patch memfd (file/cache pages, in table order)
  std::vector<uint8_t> memr;  // the MEMR section
  std::vector<Region> table;
  std::vector<std::vector<uint32_t>> lists;  // per region: the pages saved (page numbers in it)
  std::vector<std::string> paths;
  size_t regions = 0, anon = 0, file = 0, cache = 0, twice = 0, reserved = 0, shared = 0;
  uint64_t pages = 0, bytes = 0;
  size_t unreported = 0;          // file mappings with changed pages that smaps showed none in
  uint64_t unreported_pages = 0;
};

// Writes this process's guest memory into memfds. Every other guest thread must stand still
// (swap_record.h's freeze). False, with `why`, where something here cannot be swapped yet.
bool take(Image& img, char* why, size_t why_len);
void drop(Image& img);

// Reads the MEMR section of a record back into img's table, page lists and paths (no memfds:
// those arrive as descriptors, `memfds` of them).
bool parse(const uint8_t* rec, size_t n, Image& img, uint32_t* memfds);

// Hashes the saved pages of each region again as memory now holds them, and compares them with
// the image: what a restore must give. Returns the number of regions that differ.
size_t check(const Image& img, char* first_bad, size_t len);

}  // namespace idroid::swapout
