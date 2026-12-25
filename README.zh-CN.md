<h1 align="center">iDroid for HarmonyOS NEXT</h1>

<p align="center">
  <a href="README.md">English</a> · <a href="README.fr.md">Français</a> · <b>简体中文</b>
</p>

<p align="center">
  <a href="https://github.com/tiann/iDroid">iDroid</a> 的非官方 HarmonyOS NEXT 移植版：<br>
  在华为手机上，以普通应用的形式原生运行未经修改的 iOS。<br> 无需刷机，无需 root，不模拟 CPU。
</p>

<p align="center">
  <a href="#当前状态">当前状态</a> ·
  <a href="#已完成的工作">已完成的工作</a> ·
  <a href="#路线图">路线图</a> ·
  <a href="#构建">构建</a> ·
  <a href="https://github.com/tiann/iDroid">上游 iDroid</a> ·
  <a href="KNOWN-ISSUES.md">已知问题</a>
</p>

---

> 本文是[英文 README](README.md) 的译文，如有出入，以英文版为准。文中链接的文档均为英文。

本仓库是 **[tiann/iDroid](https://github.com/tiann/iDroid) 的一个 fork**。iDroid 在 arm64 Android 上运行未经修改的 iOS 固件（iOS 27.2.1 / 24B156，`iPhone14,7`）的用户空间，既不模拟 CPU，也不使用虚拟机监控器：一个名为 `ikernel` 的小程序代替苹果的 XNU 内核，响应 iOS 进程的系统调用、Mach IPC 和 IOKit 请求，而这些 iOS 进程就是普通的 Linux 进程。整体构想、`ikernel`、`fwprep` 和 GPU 栈都是上游作者的成果；本 fork 补充的是让它们在 **HarmonyOS NEXT** 上运行所需的部分。

> **仍在开发中，属于研究性质。** 在唯一的一台测试机上，iOS 通常能在一分钟内启动到主屏幕，画面由手机的 GPU 绘制，“设置”“备忘录”“时钟”和“照片”可以打开。其他应用尚未测试，或者还不能用。请不要指望它能当作日常手机使用。
> 本仓库不包含任何苹果软件：应用会直接从苹果的服务器把固件下载到你的设备上。

## 为什么 HarmonyOS NEXT 是不同的目标平台

HarmonyOS NEXT 本身没有 Android 运行时。Android 应用运行在一个兼容容器里（卓易通，即 DroiTong，也称 AnCo，`anco_hmos`）。它看起来像 Android 16，但并不是。在测试机上，它与真正的 Android 手机有若干差异，使上游 iDroid 的假设不再成立：

| 方面 | 容器的行为 | 本 fork 的对策 |
| --- | --- | --- |
| **进程数上限** | Android 的幽灵进程限制（32 个）被强制执行且无法解除：既没有开发者选项页面，也没有 ADB。应用的存活进程达到约 31 个时，`launchd` 就会被 SIGKILL，而 iOS 需要 60 个以上。 | 进程预算：按需准入、分级清退（29 个宿主进程）。在此之上还有**进程换出**：空闲的 iOS 进程被冻结并保存，其宿主进程随即退出。这样 iOS 能看到自己的全部进程，而宿主看到的进程数始终不超过上限。 |
| **地址空间** | 用户虚拟地址为 39 位。内核把 `[vdso]` 和 `brk` 映射到上游为客户进程预留的范围内，并且在固定映射与之冲突时返回 `EFAULT`，而不是 `EEXIST`。 | `ikernel` 链接到 256 GiB 处，大块匿名内存的 `mmap` 被重定向到 336–448 GiB 并支持重试，客户窗口中被宿主占用的空洞会被跳过。 |
| **系统调用拦截** | 容器的 seccomp 策略拒绝 `SECCOMP_RET_TRAP`。 | 加载时把客户代码中的 `svc #0x80` 指令改写为 `UDF`，通过 `SIGILL` 进入同一个分发器。 |
| **指针认证** | 麒麟 9020 有 `FEAT_FPAC` 但没有 `FEAT_FPACCOMBINE`，而且 PAC 密钥无法关闭。失败的 `AUT*` 指令会触发异常，对未签名指针执行 `BLRAA`/`RETAA` 会破坏 PC。 | `fwprep` 把 HINT 空间的 PAC 指令改成 `NOP`，其余的由 `ikernel` 在 `SIGILL` 时模拟；对于保持原样的二进制文件（`libcorecrypto`，以便通过 FIPS 自检），则从被破坏的取指地址中恢复。 |
| **Mach fileport** | `recvmsg(MSG_PEEK)` 会丢掉 `SCM_RIGHTS` 文件描述符。 | 不再窥视，而是以原子方式接收描述符并重新入队。 |
| **GPU** | Maleoon 920 支持 Vulkan 1.3，但没有 `metal2vulkan` 所需的 `shaderInt64`，也没有 Mesa 驱动。 | Vulkan 适配层把每个着色器中的 64 位整数改写成一对 32 位整数；由于容器不显示任何 `ASurfaceControl` 图层，应用把 GPU 生成的画面绘制到自己的视图中。不含 GPU 部分的安装包使用 CPU 绘制。 |
| **Surface 限流** | 启动画面以 90 Hz 重绘，塞满了容器的合成器，导致界面卡死。 | 启动覆盖层以 1 Hz 更新，并提供实时遥测和 **Share logs** 按钮。 |

以上每一项后备方案都由启动时的能力检测（`ikernel --check-caps`、`ikernel --probe-host`）决定是否启用，因此运行普通 Android 的手机走的仍是与上游相同的快速路径。

逐文件的详细说明：[docs/harmonyos-droitong.md](docs/harmonyos-droitong.md)。

## 当前状态

测试机：**华为 Pura X（`VDE-AL10`）**，麒麟 9020，16 GB 内存，HarmonyOS 7.0.0.111，卓易通（DroiTong）为 Android 16 / API 36，Linux 6.6.98。以下为 2026 年 12 月 25 日的状态（测试版本 671）。

| | |
| --- | --- |
| 设备检查、固件下载与准备 | 可用。已准备 10.8 GB 固件，Data 卷已格式化。 |
| `launchd` 与 iOS 27.2.1 核心组件 | 可以启动。FIPS 自检、`SpringBoard`、`backboardd`、`installd`、`securityd` 等均能启动，iOS 无崩溃。 |
| 显示、触控、音频、音量 | 可用：手机屏幕上显示真正的 iOS 启动标志和主屏幕。 |
| 主屏幕 | **可用。** 启动后约 35 至 60 秒出现图标。2026 年 12 月 22 日时还需要 2 至 3 分半钟。 |
| 打开应用 | **“设置”“备忘录”“时钟”和“照片”可以打开**：4 次启动中 16 次打开全部成功。“日历”、Safari、其他内置应用和第三方应用尚未认真测试。 |
| 时钟 | 计时器和闹钟会显示提醒并响铃，通常晚 3 至 15 秒。 |
| 搜索 | 下拉即可打开，使用过其他应用后也可以（8 次中成功 7 次）。 |
| 键盘 | 在“设置”的搜索栏中可用，计时器响过之后也可用（7 次全部成功）。其他应用未测试。 |
| 硬件图形 | 在 Maleoon 920 上可用：iOS 整个屏幕都由 GPU 绘制，滚动“设置”时每秒 51 至 56 帧，打开应用时常低于 20 帧。 |
| 蓝牙 | 已去除：容器没有为 iOS 提供蓝牙芯片。“设置”中的蓝牙开关显示为灰色。 |
| 其他 HarmonyOS 设备 | 未测试。 |

这台手机上的已知问题：

- 在计时器响铃时打开应用，键盘常常不出现，或者应用打不开。
- 刚在其他应用中输入过文字时，“备忘录”可能要 12 秒以上才出现。
- 有些启动比较慢，因为 iOS 在等待尚未分到进程名额的服务。
- “天气”和“日历”小组件一直是空白；上次查看时，“照片”中有些按钮绘制不正确。

## 已完成的工作

**1. 实测宿主环境，而不是靠假设。** 通过五轮真机探测（`kernel/compat/host_probe.cpp`），确定了上文所述的虚拟地址布局，以及 seccomp、PAC、fileport 和进程创建的行为。每一项变通办法都以探测结果为前提。

**2. 可在 HarmonyOS 上启动的构建。** `libikernel.so`、`libfwprep.so`、GPU 宿主程序和 iOS 侧的守护进程（音频、DNS 桥接、安装器、定位）可以离线构建成一个已签名的 APK，约需 10 秒（[docs/harmonyos-build-guide.md](docs/harmonyos-build-guide.md)）。应用会在设置向导中如实说明容器的限制（橙色的“受限”模式），并增加了宿主兼容性检测和 **Share logs**。

**3. 让 iOS 在这颗 CPU 上启动。** 针对有 `FEAT_FPAC` 而无 `FEAT_FPACCOMBINE` 的 PAC 处理、不依赖 seccomp 的系统调用拦截、高地址链接基址，以及 fileport 后备方案（见上表）。有了这些，`newfs_apfs` 能够格式化 Data 卷，`launchd`、`Obliterator`、`MSUEarlyBootTask` 和 `FIPS_POST` 均可通过。

**4. 修复较慢的启动所暴露出来的上游并发缺陷。** Bionic 静态 libc 的 `fork()` 没有锁住 `stdio` 的 `sglue_mutex`，因此约 10% 的 `xpcproxy` 子进程会在 `sysconf(_SC_NPROCESSORS_CONF)` 中死锁。通过在第一次 fork 之前缓存 CPU 数量，并替换 `fopen("/proc/meminfo")`，卡死的进程从 57 个降到 0 个；代码签名锁现在也会在 `fork()` 期间保持持有。

**5. 在 29 个进程之内运行。** 串行化的进程创建闸门、根据 `launchd` 所监视端口的按需准入、XNU 式的脏状态跟踪（优先清退可空闲退出且状态干净的守护进程）、受保护的核心守护进程，以及为受限宿主精简的 `launchd` 任务列表（`fwprep job -constrained-procs`）。这些措施合在一起，让原本 75 秒内就会被杀死的 `launchd` 得以持续运行，并使手机能够到达主屏幕。容纳不下的进程会尽可能换出（见下一点），否则就被结束。

**6. 进程换出**（[docs/process-swapping-plan.md](docs/process-swapping-plan.md)）：

| 阶段 | 内容 | 状态 |
| --- | --- | --- |
| 0. 测量 | 普查换出时必须保留的内容，以及哪些情况使进程不能换出。 | 已完成。每个进程的每个线程都停在可重启的调用中，非核心守护进程没有阻碍因素：可行。 |
| 1. 原地冻结与解冻 | 让每个线程停在安全点，并把阻塞的调用回退到其陷入指令。 | 已完成。在手机上 603 次冻结成功 588 次，每次 2–4 毫秒，无崩溃；15 次失败是 workloop 同步等待所致，已在阶段 2 修复。 |
| 2. 序列化内核状态 | 换出记录（kqueue、workqueue、psynch、ulock、IOKit、内存条目、套接字、信号等），原地拆除并重建。 | 已完成。353 次冻结全部重建并通过验证。 |
| 3. 真正换出 | 内存存入 memfd，描述符交给 `launchd` 的进程，静默退出，由 `launchd` fork 恢复。 | 已完成。换入需 85–210 毫秒；`distnoted`、`tccd`、`keybagd` 和 `notifyd` 恢复后能继续响应。 |
| 4. 触发条件与预算 | 由消息、信号、定时器或套接字数据唤醒；预算优先选择换出，清退作为后备。 | 已完成，此后的每个版本都在使用。期间修复了：进程换出过程中丢失消息（计时器响铃没有声音），以及某个服务被换出导致屏幕卡死。 |
| 5. 加固 | 针对可重启调用的客户侧测试和 ABI 测试；长时间运行测试。 | 大部分尚未完成。 |

**7. 打开应用。** 不执行 RunningBoard 看门狗发起的终止（与调试器下的情形相同）；正在打开的应用及其等待的服务优先获得名额；用户正在等待的服务会先于其他服务换入。在早期的一次五个应用的测试中，只有“时钟”能打开；现在“设置”“备忘录”“时钟”和“照片”可以依次打开。

**8. 更快的启动。** 服务在答复 SpringBoard 之前一直保有名额；共享缓存的代码只在应用每次更新后扫描一次，而不是每次启动都扫描；在这台手机上只会浪费时间的服务（例如蓝牙服务）已被去除。

**9. 在 Maleoon 920 上绘制 iOS。** 着色器被改写为不使用 64 位整数，Core Animation 的两个计算内核改为渲染通道运行，全屏渲染通道也不再中途重启。“设置”的滚动超过每秒 50 帧：使用 CPU 时约为 25 帧，最初的 GPU 版本为 5 帧。如果连续两次启动都没有到达主屏幕，iOS 会退回 CPU 绘制（尚未在手机上试过）。

**10. 计时器、搜索和键盘。** 计时器或闹钟要先后用到大约 15 个程序，才能显示提醒并播放声音；现在会在到时前不久为它们腾出名额，响铃结束后再归还。用户需要搜索和键盘时，它们也能分到名额。

**11. 开发者链接**（`scripts/devlink.py`、`DevLink.java`）：通过 Wi-Fi 提供日志、实时日志、APK 更新、截图、换出演练和主屏幕按钮命令，适用于没有 ADB 的手机。

## 路线图

工作清单见 [docs/harmonyos-roadmap.md](docs/harmonyos-roadmap.md)。其中列出了移植完成的标准（应用稳定运行、性能更好、启动更快），以及每个目标对应的里程碑、已知情况和剩余工作。接下来先处理上面列出的问题，然后是苹果的其余应用和第一批第三方应用。

## 构建

HarmonyOS 版本就是 Android 版本加上受限宿主的选项。指南中有确切的命令、已缓存的离线工具链，以及关于签名密钥的警告（签名不同的 APK 会迫使你在容器中卸载应用，从而删除 10.8 GB 的固件）：

- [docs/harmonyos-build-guide.md](docs/harmonyos-build-guide.md)：离线构建 `ikernel`、`libfwprep.so` 和已签名的 APK，约 10 秒。
- [docs/building.md](docs/building.md) 和 [docs/development.md](docs/development.md)：工具链、测试和 `ikernel` 选项（与上游共用）。

```sh
scripts/build.sh          # ikernel -> build/android/ikernel
scripts/build-apk.sh      # APK -> build/apk/idroid.apk
scripts/test-guest.sh     # 自检式客户侧与宿主侧测试
```

在这种宿主上，当设置向导检测到封闭容器时，应用会自动以 `--max-procs 27` 启动 `ikernel`，并运行 `fwprep job -constrained-procs`。

## 文档

| 文档 | 内容 |
| --- | --- |
| [docs/harmonyos-droitong.md](docs/harmonyos-droitong.md) | HarmonyOS 移植：探测结果、兼容性矩阵、按文件列出的全部改动 |
| [docs/harmonyos-roadmap.md](docs/harmonyos-roadmap.md) | 目标、里程碑和工作清单 |
| [docs/harmonyos-progress-log.md](docs/harmonyos-progress-log.md) | 按时间排列的真机测试日志、根本原因和修复 |
| [docs/process-swapping-plan.md](docs/process-swapping-plan.md) | 进程换出：设计、阶段和手机上的结果 |
| [docs/harmonyos-build-guide.md](docs/harmonyos-build-guide.md) | 快速离线构建 |
| [docs/architecture.md](docs/architecture.md) | `ikernel`、应用、宿主链接和仓库结构（上游） |
| [gpu/README.md](gpu/README.md) | 硬件渲染、GPU 构建与测试（上游） |
| [KNOWN-ISSUES.md](KNOWN-ISSUES.md) | 已知问题、设备要求、GPU 支持（上游，Android） |
| [CONTRIBUTING.md](CONTRIBUTING.md) | 许可规则、DCO 签署、净室政策 |

## 上游

本项目的全部功劳归于 [iDroid 作者](https://github.com/tiann/iDroid)。他们的 README、演示视频、发布版本和问题跟踪器涵盖 Android 版本：设备要求、应用内设置向导、在 Docker 中运行、安装 `.ipa` 文件，以及在受支持的 GPU 上使用硬件加速的 Metal。基于 Vulkan 的 Metal 来自 [reims-vgpu](https://github.com/steelbrain/reims-vgpu) 和 `metal2vulkan`。

## 法律声明

这是一个独立的 fork，与 iDroid 项目、苹果、谷歌或华为均无关联，也未获得其认可。iOS 和 iPhone 是 Apple Inc. 的商标；Android 是 Google LLC 的商标；HarmonyOS 和华为是华为技术有限公司的商标。

本仓库不包含固件，也不包含苹果的代码。`kernel/gen/` 保存的是取自苹果开源 XNU 表格的系统调用和 MIG 例程的名称；`gpu/bundle/compat/` 按这些源码的写法声明了少量调用和结构，并为链接而写出了固件 IOGPU 框架中一个类的名称。固件是苹果的软件，受苹果的许可协议约束；遵守该许可协议是你自己的责任。

“iDroid”这一名称和项目图片由上游项目保留（[TRADEMARKS.md](TRADEMARKS.md)）；fork 可以自称“iDroid 的 fork”，但在发布构建之前必须采用自己的名称和图标。

## 许可证

版权所有 (C) 2026 iDroid 作者（即 git 历史中每个提交的作者）。

iDroid 是自由软件：你可以依据自由软件基金会发布的 GNU 通用公共许可证的条款重新分发和/或修改它，许可证版本可以是第 3 版，也可以是（由你选择）任何更新的版本（[LICENSE](LICENSE)）。发布本软件是希望它能有用，但**不提供任何担保**，甚至不包括对**适销性**或**特定用途适用性**的默示担保。每个源文件的第一行都注明了其许可证（`SPDX-License-Identifier`）。

仓库和应用中其他人的成果仍适用各自的许可证：

- `gpu/patches/` 保存对 `reims-vgpu` 和 `metal2vulkan` 的修改。这两个项目归其作者所有，采用 GNU GPL（第 2 版或更新版本）或 LGPL（第 3 版或更新版本）；这些补丁以及构建 bundle 时使用的 `gpu/bundle/compat/` 采用同样的许可证（`GPL-2.0-or-later OR LGPL-3.0-or-later`）。应用中包含这两个项目，由 `gpu/sources.lock` 固定的提交的源码加上这些补丁构建而成。
- `tools/fwprep/aea/` 是 blacktop 的作品，采用 MIT 许可证（[其 LICENSE](tools/fwprep/aea/LICENSE)）。

贡献内容适用其所修改文件的许可证，并依据 Developer Certificate of Origin 签署：[CONTRIBUTING.md](CONTRIBUTING.md)。
