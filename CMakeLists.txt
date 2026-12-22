# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.22)
project(idroid LANGUAGES CXX ASM)

# Android arm64 only: configure with the NDK toolchain (scripts/build.sh).
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_compile_options(-Wall -Wextra -Wno-unused-parameter -fno-exceptions -fno-rtti
                    -fno-stack-protector -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0)

add_executable(ikernel
  kernel/main.cpp
  kernel/log.cpp
  kernel/darwin.cpp
  kernel/vm.cpp
  kernel/loader.cpp
  kernel/code_sites.cpp
  kernel/commpage.cpp
  kernel/counter.cpp
  kernel/path.cpp
  kernel/identity.cpp
  kernel/signals.cpp
  kernel/signed_pc.cpp
  kernel/swap_census.cpp
  kernel/swap_record.cpp
    kernel/swap_out.cpp
    kernel/swap_in.cpp
  kernel/isa_compat.cpp
  kernel/entry.S
  kernel/trap.cpp
  kernel/bsd.cpp
  kernel/bsd_aio.cpp
  kernel/bsd_lock.cpp
  kernel/bsd_fd.cpp
  kernel/bsd_sysctl.cpp
  kernel/bsd_proc.cpp
  kernel/bsd_fs.cpp
  kernel/bsd_net.cpp
  kernel/bsd_if.cpp
  kernel/bsd_misc.cpp
  kernel/fileport.cpp
  kernel/codesign.cpp
  kernel/mach.cpp
  kernel/mig.cpp
  kernel/ipc.cpp
  kernel/iosurface.cpp
  kernel/gpu.cpp
  kernel/shm.cpp
  kernel/proc.cpp
  kernel/memobj.cpp
  kernel/iokit.cpp
  kernel/battery.cpp
  kernel/sensors.cpp
  kernel/torch.cpp
  kernel/wifi.cpp
  kernel/hostlink.cpp
  kernel/threads.cpp
  kernel/kevent.cpp
  kernel/compat/host_caps.cpp
  kernel/compat/host_probe.cpp
  kernel/compat/scudo_mmap_wrap.cpp
)
target_include_directories(ikernel PRIVATE kernel)
# Link above kGuestHiMac (192 GiB) and well below the 39-bit ARM64 VA ceiling (512 GiB),
# and wrap mmap/mmap64 so Bionic's Scudo 8.25 GiB primary_reserve is placed above 288 GiB
# instead of bottom-up at 0x10000 overlapping the guest range [4 GiB, 192 GiB).
target_link_options(ikernel PRIVATE -static -Wl,--image-base=0x4000000000 -Wl,--wrap=mmap -Wl,--wrap=mmap64)
