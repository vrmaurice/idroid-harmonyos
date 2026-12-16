<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Fast Offline Build Guide (HarmonyOS NEXT / DroiTong Port)

This guide explains how to build `ikernel`, `libfwprep.so`, and the full signed `idroid.apk` on this workstation in **~10–15 seconds**, **100% offline**, without re-downloading Go 1.26, Go modules, Rust crates, or rebuilding unchanged components.

---

## Why Other Builds Accidentally Re-Download Go

- The system Go binary at `/usr/local/go/bin/go` is **Go 1.25.6**.
- `tools/fwprep/go.mod` specifies `go 1.26.0`, which causes Go's automatic toolchain manager (`GOTOOLCHAIN=auto`) to download `go1.26.0` into `~/go/pkg/mod` (and fail or stall on slow/sandboxed networks).
- **Go 1.26.0 and all Go module dependencies are ALREADY cached** inside the gitignored directory:
  `iDroid/build/gocache` (`mod/golang.org/toolchain@v0.0.1-go1.26.0.darwin-arm64`).
- Pointing `GOPATH`, `GOMODCACHE`, and `GOCACHE` at `iDroid/build/gocache` makes `go test` and `scripts/build-fwprep.sh` run **instantly and completely offline** (even inside a network-disabled sandbox).

---

## Required Environment Variables

Run all commands from the `iDroid` repository root with these exact paths:

```bash
export REPO="$(pwd)"  # the iDroid checkout
export GOPATH="$REPO/build/gocache"
export GOMODCACHE="$REPO/build/gocache/mod"
export GOCACHE="$REPO/build/gocache/build"
export ANDROID_HOME=/opt/homebrew/share/android-commandlinetools
export ANDROID_NDK=/opt/homebrew/share/android-commandlinetools/ndk/28.2.13676358
export PATH="/opt/homebrew/opt/openjdk@21/bin:/usr/local/go/bin:/opt/homebrew/bin:/usr/bin:/bin"
```

### Pre-Built Artifacts Already Present in `build/` (Do Not Delete!)

Leave these directories intact inside `iDroid/build/` — `scripts/build-apk.sh` automatically packages them into `idroid.apk` without rebuilding them:

| Directory | Contents | Build time saved |
| --- | --- | --- |
| `build/gocache/` | Cached Go 1.26.0 toolchain + all `fwprep` Go modules | Several minutes + network |
| `build/gpu/` | `libgpuhost.so`, `libreims_vgpu.so`, `libreims_vgpu_compile.so`, iOS/watchOS/macOS `reims-graphics.bundle` | 5–10+ minutes (Rust + Xcode) |
| `build/guest-audio/` & `build/guest-audio-mac/` | `iDroidAudio.driver` | Xcode iOS SDK build |
| `build/guest-dns/` | `idroid-dns` | Xcode iOS SDK build |
| `build/guest-installer/` | `idroid-installd` | Xcode iOS SDK build |
| `build/guest-location/` | `idroid-location` | Xcode iOS SDK build |
| `build/debug.keystore` | Consistent APK signing key so APKs install **over** the existing app in DroiTong without wiping the 10.8 GB iOS firmware | Preserves on-device firmware |

> **CRITICAL:** Never delete `build/debug.keystore`! Installing an APK signed with a different key forces uninstalling the app in DroiTong, which deletes the downloaded 10.8 GB iOS 27.2.1 firmware and prepared root filesystem.

---

## Fast Copy-Paste Commands

### 1. Incremental `ikernel` Native Rebuild (~2–4 s)

```bash
ANDROID_NDK=/opt/homebrew/share/android-commandlinetools/ndk/28.2.13676358 \
  $REPO/scripts/build.sh
```

Output: `build/android/ikernel` (packaged as `lib/arm64-v8a/libikernel.so`).

### 2. Full Signed APK Rebuild (Auto-Rebuilds `libfwprep.so` + Java App, ~10 s)

> **Important sandbox/macOS note:** Run `rm -rf build/apk` before `scripts/build-apk.sh` (or run `build-apk.sh` as its own command). On macOS APFS/sandboxed overlays, overwriting a previously created `build/apk/assets/NOTICES.txt` can fail with `cat: stdout: Operation not permitted`. Removing `build/apk` only deletes the APK staging folder (never `build/debug.keystore`, `build/gocache`, `build/gpu`, or `build/guest-*`).

```bash
rm -rf $REPO/build/apk && \
GOPATH=$REPO/build/gocache \
GOMODCACHE=$REPO/build/gocache/mod \
GOCACHE=$REPO/build/gocache/build \
ANDROID_HOME=/opt/homebrew/share/android-commandlinetools \
ANDROID_NDK=/opt/homebrew/share/android-commandlinetools/ndk/28.2.13676358 \
PATH=/opt/homebrew/opt/openjdk@21/bin:/usr/local/go/bin:/opt/homebrew/bin:/usr/bin:/bin \
  $REPO/scripts/build-apk.sh
```

Output: `iDroid/build/apk/idroid.apk` (~21.5 MB).

### 3. Verify APK Signature (~1 s)

```bash
/opt/homebrew/share/android-commandlinetools/build-tools/36.0.0/apksigner verify --verbose \
  $REPO/build/apk/idroid.apk
```

### 4. Run `tools/fwprep` Go Unit Tests Offline (~1–2 s)

```bash
cd $REPO/tools/fwprep && \
GOPATH=$REPO/build/gocache \
GOMODCACHE=$REPO/build/gocache/mod \
GOCACHE=$REPO/build/gocache/build \
PATH=/usr/local/go/bin:/opt/homebrew/bin:/usr/bin:/bin \
  go test -v -run 'TestConstrainedProcsPrune|TestPrune|TestEnsureOwnJobs|TestJobRepruneOldRoot|TestDNSJob|TestPAuth|TestCache' .
```

*(Note: `TestFirmwareFD` creates a Unix domain socket under `/var/folders/...`, which fails inside the macOS read/write sandbox with `operation not permitted`; all other unit tests pass offline.)*

### 5. Validate App String Translations

```bash
python3 $REPO/scripts/check-translations.py \
  --res $REPO/app/res
```

### 6. Rebuilding GPU Host (Only If Modifying `gpu/` or `work/src/reims-vgpu`)

`build/gpu/` is already built and cached. If it ever needs rebuilding offline, use:
- Rust toolchain: `nightly-2026-11-03` (`aarch64-apple-darwin` + `aarch64-linux-android` targets already installed).
- Set `RVG_COMMITTED_METALLIBS=1` so the build uses committed `.metallib` shaders instead of requiring Apple's `MetalToolchain` Xcode component.

### 7. Symbolizing Host Crash/Deadlock Stack Traces from Device Logs

When `ikernel.log` reports `host pc 0x4000...` or `host frame N 0x4000...`, symbolize directly against the unstripped `build/android/ikernel` binary:

```bash
/opt/homebrew/share/android-commandlinetools/ndk/28.2.13676358/toolchains/llvm/prebuilt/darwin-x86_64/bin/llvm-addr2line \
  -e $REPO/build/android/ikernel -f -C <addr1> <addr2> ...
```
