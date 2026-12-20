# 参照项目对照：MCubeAIOS

本文件把 [MCubeHub/MCubeAI-OS](https://github.com/MCubeHub/MCubeAI-OS) 与 GNOS 放在同一张表里，
只写能复核的东西，并标出哪些是它的作者声明、哪些是我实测。抓取时间 **2026-12-20**。

## 一、基本事实

| 项 | MCubeAIOS | GNOS |
|---|---|---|
| 语言 | C，`-std=gnu11`（`Makefile:36/45/60`） | C，`-std=gnu11`（`Makefile:115`） |
| 规模 | 89 个 `.c` / **39,821 行**；30 个 `.h` / 2,559 行 | `src/` 386 个 C/H/S / 约 11 万行（wc 口径） |
| 仓库体积 | 3.2 MB | 199 MB（含 `cot/`、`VibeOS/`、`downloads/` 等非内核内容） |
| 提交数 | 24（其中 13 个 `auto: 同步` + 1 个 `自动同步`，共 14 个非开发提交） | 202 |
| 时间 | M1–M9 全部落在 2026-10-23 / 10-24；公开视频 2026-10-31 | 2026-08-09 出生，至今持续提交 |
| AI 参与 | TRAE + DeepSeek-v4.1-flash-1017（作者声明） | 见 [`AI-PROVENANCE.md`](AI-PROVENANCE.md) |
| 作者 | Kreeky，14 岁（B 站 884 粉丝） | 六年级学生（README 自述） |
| 引导 | 自研 UEFI loader（ELF `PT_LOAD` 手工映射） | Limine（BIOS + UEFI），另有自研 gnu-efi loader 未纳入 `make all` |
| 用户态 | 自研 libc / shell / coreutils | **musl / BusyBox 1.38 / Bash 5.3 / coreutils 9.9 / OpenRC** |
| ABI | 自有号段（号与 Linux x86_64 对齐，共 60 个）+ `ai_*` 0x400 段 | Linux x86-64 syscall ABI，305 个号全部有 handler |
| systemd | **无**（`systemd`/`busybox`/`musl`/`/sbin/init` 全仓零命中） | Debian trixie systemd 257.13 作为 host PID 1 进 `main()` |
| 桌面 | 合成器 `desktop.c` 5,619 行 + 浏览器 2,179 行 + 输入法 2,376 行 | Wayland 桌面（`/dev/fb0` 可 mmap） |

## 二、时间线（git 记录）

```
2026-10-23  M1  UEFI loader、GOP/串口控制台、GDT/IDT/panic
2026-10-23  M2  物理帧分配器、vmalloc、slab、缺页钩子、自检
2026-10-23  M2.5 higher-half 运行
2026-10-23  M3/M4 PIT、软定时器、自旋锁、内核线程
2026-10-23  M4  用户态、syscall ABI、PID 1
2026-10-23  M5  块层、FAT32、VFS、tmpfs/devfs、文件系统调用
2026-10-23  M6  PCI、e1000、IPv4/ARP/ICMP/UDP/DNS
2026-10-23  M7  用户态 libc、fork/exec/wait、pipe、交互 shell
2026-10-23  M8  帧缓冲/输入 syscall、桌面合成器、GUI 应用
2026-10-24  M9  AI daemon、本地 GGUF 推理、工具与审计
2026-10-25 … 2026-11-18  13 次 auto: 同步 + 1 次 自动同步（共 14 个非开发提交）
```

九个里程碑的主体在**两天内**完成，之后只有自动同步提交。这既说明爆发力，
也说明没有细粒度开发轨迹可考——和 GNOS 的 202 条语义化提交是两种形态。

## 三、它做得好的地方（值得抄）

1. **AI 不进内核。** `aiosd` 在用户态，内核只保留 `ai_*` 号段、共享通道、64 项审计环。
   理由写在 `docs/architecture.md` 里：模型文件解析、GB 级内存、第三方格式都是攻击面。
2. **验收矩阵带 ID。** `docs/acceptance.md` 116 行，每条有编号、验证方式、硬性通过条件；
   `make test` 断言串口里程碑标记，包括 `AI_DAEMON_OK`/`AI_MODEL_OK`/`AI_TOOL_OK`/`AI_CHAT_OK`。
3. **桌面完成度高。** 合成器 + 输入路由 + 中文输入法 + 浏览器 + 幻灯片 + 设置 + 任务管理器，
   36 个用户态程序；`fb_map` 把帧缓冲映射进用户 VA 后主动 `fb_console_disable()`，不再抢屏。
4. **USB 栈是自己写的**（xHCI/EHCI/UHCI，`usb.c` 1,192 行），不是把别人的驱动拷进来。

## 四、它的边界（作者自己也承认的）

- **只到 F32 GGUF + 字节级词表 + 内置 tiny 模型**；量化、BPE、KV cache、向量记忆全在“待实现”。
- **`free()` 是空操作**，`malloc` 是 `brk` 上的 bump 分配器；`kill` 只接受 SIGTERM/SIGKILL。
- **不跑任何 Linux 用户态**：号段对齐 Linux 只是借编号，用户态是自研 libc。
- **文档轻微漂移**：README 说“7 个桌面应用”，实际 GUI 程序远超此数（browser/ime/slides 都在 M9 之后长出）。

## 五、为什么它不改变 GNOS 的口径

GNOS 的主张收在四个限定词上：**AI 沉浸式编程 + C11 + 御三家零署名 + systemd 到 `main()`**。
MCubeAIOS 满足前三条中可核验的部分（C11 ✓、AI 写 ✓、无 Gemini/Claude/GPT ✓），
**唯独不跑 systemd**——它连 Linux 用户态都不跑。

所以它是**同赛道、同语言、更早**的参照项目，而不是反例：
- 若把口径放宽成“第一个 AI 写的 C11 Unix-like 内核”，**这个头衔是它的**（2026-10-31 公开，10-23 成型）。
- 只有“真发行版用户态 + systemd 作为 host PID 1”这一格，目前仍是 GNOS 独占。

## 六、复核命令

```bash
git clone --depth 1 https://github.com/MCubeHub/MCubeAI-OS && cd MCubeAI-OS

grep -n -- '-std=' Makefile                      # gnu11
find . -name '*.c' -not -path './.git/*' | wc -l # 89
find . -name '*.c' -not -path './.git/*' -exec cat {} + | wc -l   # 39821
git log --oneline | wc -l                        # 24
git log --oneline | grep -c 'auto: 同步'          # 13（另有 1 个 `自动同步`）
grep -rIl -i 'systemd\|busybox\|musl' . --exclude-dir=.git      # 空
grep -rhoE 'SYS_[A-Z0-9_]+' . --include=*.c --include=*.h | sort -u | wc -l  # 60
```
