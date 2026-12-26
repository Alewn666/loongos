# LoongOS BSD 化路线方案（v1.0）

> 撰写日期：2026-11-21
> 被评估代码：`loongos/arm/本体`（LoongOS 58.0-C-loong，285 文件 / 75 个 .c）
> 目的：把「纯自研内核」这条路线，从「Linux 味道的教学内核」推向「有 BSD 血统的完整系统」
> 本文与《演进路线_逐项状态.md》互补：那份是功能清单，这份是**架构血统**清单。

---

## 一、先定义：什么叫「趋近 BSD」

「像 BSD」不是一个感觉，是三层可验证的东西。三层混着做，必然做成四不像。

| 层 | 内容 | 验收方式 | 代价 |
|---|---|---|---|
| **L1 形** | 目录树、启动链、rc.d、rc.conf、login、dmesg、sysctl、pkg、风格 | 敲命令看输出，肉眼可判 | 低 |
| **L2 骨** | vnode/VFS 全操作、UFS 血统磁盘格式、uid/gid/mode、信号/进程组/终端层、GEOM 式块设备、socket API、kqueue | 判据脚本可测 | 中～高 |
| **L3 血统** | FreeBSD ELF ABI + sysvec → 直接跑 FreeBSD 二进制 → 移植 FreeBSD libc | **跑通一个 FreeBSD 官方二进制** | 极高 |

**核心判断：L1 可以刷出来，L2 必须真做，L3 才是「血统」的硬证明。**
只做 L1 = 披着 BSD 皮的玩具；做到 L2 = 真 BSD 架构的自研系统；摸到 L3 = 可以对外说「BSD 兼容」。

---

## 二、现状 vs BSD：诚实差距表

按你代码真实证据逐条比，不打马虎眼。

| # | 维度 | 现状（代码证据） | BSD 标准 | 差距 |
|---|---|---|---|---|
| 1 | 命令执行 | `kernel.c` 内置 **52 个 `cmd_*`**，shell 在内核里 | `/bin/sh` 是**用户态 EL0 程序** | **结构性** |
| 2 | 用户态生态 | `user/loslib.h` 只是 syscall 桩，无 libc | libc + /bin + /sbin + /usr/bin | **缺整个用户态** |
| 3 | 登录 | `auth_cred.h` + `crypto.c`，单一 root 口令 | `getty` → `login` → `/etc/master.passwd`（`pwd_mkdb`） | 缺 |
| 4 | 启动链 | `BOOTAA64.EFI` → `kernel.c` → 直接进桌面 | `loader.efi` → 菜单 → kernel → `init(8)` → `rc(8)` → `/etc/rc.d` → getty | 缺 |
| 5 | 文件系统 | `fs.c`：4096B 块 × 256 块 = **1MB**、128 inode、无软/硬链接 | UFS2：8K 块 + 直接/间接/二重/三重块 + 软更新 | **数量级** |
| 6 | VFS | `vfs.h` 只有 `lookup/read/listdir/stat`，只接 `/proc` `/dev` 伪 fs，**只读** | `vnode_ops` 15 个操作 + `v_usecount` + 名字缓存 + `struct mount` | 一半 |
| 7 | 权限 | inode 只有 `uid` + **一个 `FM_PRIVATE` 位** | uid/gid + mode 12 位（含 setuid/setgid/sticky）+ `vaccess()` + umask | 缺 |
| 8 | 进程 | `NPROC=4`、三态、**合作式**、同时只允许一个活跃子 | `struct proc` + kthread + COW + 多进程并发 + rlimit | **结构性** |
| 9 | 信号 | **无** | signal 全套 + 进程组 + 会话 + 控制终端 | 缺 |
| 10 | 终端 | 直接写 UART | tty 层 + line discipline（规范模式/回显/`^C`/`^Z`） | 缺 |
| 11 | 网络 | `net.c`/`tcp.c` 教学 TCP，无 socket 抽象 | BSD socket API：`socket/bind/connect/accept/send/recv` | 缺 API 层 |
| 12 | 事件 | 轮询 | `kqueue`/`kevent` | 缺 |
| 13 | 块设备 | `blkdev.c` 优先级表（已是好地基） | **GEOM**：provider/consumer 可堆叠（disk→GPT→label→fs） | 一步之遥 |
| 14 | 包管理 | `loong.c` 自研 `.lpkg` + 五态状态机 | `pkg`（manifest/MTREE/依赖求解）+ ports | 逻辑在，格式不对 |
| 15 | 内核模块 | 单二进制静态链接 | `kld` 可加载模块 / `config(5)` | 缺 |
| 16 | 源码组织 | 75 个 `.c` **平铺在一个目录** | `sys/kern` `sys/vm` `sys/fs` `sys/dev` `sys/net` `sys/arm64` | 缺 |
| 17 | 风格 | 混合 | FreeBSD `style(9)` / NetBSD KNF：8 列 tab、K&R | 便宜 |
| 18 | 许可 | MIT | BSD-2-Clause（BSD 血统的名分） | 1 小时 |

**最扎眼的一条：第 1 条。** BSD 的 `/bin/sh` 从来不在内核里。你的 52 个命令全在内核，这是当前**最反 BSD** 的结构特征，也是所有 BSD 外观（rc.d、getty、login、pkg）都落不了地的根因——那些东西本质是「用户态程序」。

---

## 三、路线：六个阶段

依赖关系是硬的：**没有用户态，就没有 init/rc；没有 syscall 面，就没有 /bin/sh；没有信号，就没有 shell 的 Ctrl-C。**

因此推荐次序：**0 → A → B → C → D → E → F**

### 阶段 0 · 名分与骨架（0.5 轮，低风险）

| 动作 | 落点 |
|---|---|
| 许可改 **BSD-2-Clause** | 每个 `.c/.h` 文件头替换 |
| 风格改 `style(9)`/KNF | 8 列 tab、函数名小写、声明后空行、`/* */` |
| 目录拆 `sys/` | 现 75 个文件按 `sys/kern vm fs net dev arm64` 归类，`build.sh` 的 `KERN_SRCS` 同步 |
| `BOOTAA64.EFI` → `loader.efi` | 加启动菜单，内核路径 `/boot/kernel/kernel`，`/boot/defaults/loader.conf` |
| 版本号 | `61.0-bsd0` |

**判据**：拆目录后 `kernel.elf` **md5 逐字节不变**（沿用你现有的「零扰动」习惯）。

---

### 阶段 A · 用户态化：把 shell 赶出内核（2～2.5 轮）★最高优先

这是整个 BSD 化的**总闸门**。做完这一步，后面每一步都能顺势长出来；不做，后面全是假动作。

**要做的事：**

1. **最小 libc**（`lib/libc/`）：先用 ~20 个函数撑住 shell
   - BSD 味必须有的：`strlcpy` `strlcat` `arc4random` `getprogname/setprogname`
2. **补 syscall**（当前只有 12 个左右，缺一大片）：

   | 类别 | 要补 |
   |---|---|
   | 进程 | `wait4`（替 `wait`）、`kill`、`getppid`、`setuid` |
   | 文件 | `open` 加 `O_CREAT/O_TRUNC/O_APPEND`、`stat/fstat`、`unlink`、`mkdir/rmdir`、`rename`、`chmod/chown`、`link/symlink`、`getcwd/chdir` |
   | I/O | `pipe`、`dup/dup2`、`fcntl(F_DUPFD/F_GETFD/F_SETFD)`、`ioctl` |
   | 终端 | `isatty`、`tcgetattr/tcsetattr`（先只做开关回显） |

3. **`/bin/sh`**：优先直接移植 **pdksh/oksh**（BSD 血统的 ksh，代码干净、无 GPL 传染），比自写省一半时间且自带 job control。
4. **迁命令**：52 个 `cmd_*` → `/bin/ls` `/bin/cat` `/bin/cp` `/bin/mv` `/bin/rm` `/bin/ps` `/bin/mount` `/sbin/ifconfig` 等。**内核里 `cmd_*` 归零**，只保留极少数调试命令走 `DB_` 前缀。

**判据**：
- `grep -c "cmd_" kernel.c` = 0
- `/bin/sh` 能跑 `ls | grep .c > /tmp/x`
- `ps` 显示真实 pid/ppid/state
- 内核体积下降（52 条命令的字符串和逻辑迁走后，`.text` 应明显缩小）

**风险**：这是破坏性最大的一轮，`golden_behavior.txt` 29 条会全破。→ 见第七节「双基线」。

---

### 阶段 B · BSD 启动链（2 轮）

用户态有了，才能真做启动流程。

| 组件 | 内容 |
|---|---|
| `init(8)` | pid=1，读 `/etc/ttys`，按 `rc.conf` 跑 `rc`，失败进单用户 |
| `/etc/rc` + `/etc/rc.d/*` | **rcorder 语义**：脚本头 `# PROVIDE:` `# REQUIRE:` `# BEFORE:` `# KEYWORD:` |
| `/etc/defaults/rc.conf` + `/etc/rc.conf` | 双层：默认值 vs 覆盖，`rc_conf_value()` |
| `/etc/fstab` + `mount -a` | 挂载表落盘，替换现在的硬编码挂载 |
| `getty` + `login` | `/dev/ttyv0` `console`；`login:` 提示符 |
| 单用户模式 | 内核参数 `-s` → 只挂 root、跑 `/bin/sh` |
| `dmesg` | 环形缓冲 + `/var/run/dmesg.boot` |
| `service` 命令 | `service foo start/stop/status` |

**判据**：
- 串口/图形控制台停在 `login:`，输密码进 `/bin/sh`
- `service -e` 列出完整依赖排序
- 改 `/etc/rc.conf` 一行 → 对应服务启停生效
- `boot -s` 进单用户

---

### 阶段 C · 权限 / 信号 / 终端（2.5 轮）

这三件是一组，共同支撑「多用户 + 交互式 shell」。

**C1 权限**
- inode 的 `uid` 扩成 `uid/gid/mode`（12 位），加 `umask`、`vaccess()`
- `/etc/passwd` `/etc/master.passwd` `/etc/group`
- **`pwd_mkdb` 风格**：`/etc/pwd.db`（可读）+ `/etc/spwd.db`（0600），哈希用 BSD 的 `$6$`（sha512crypt，已有 `crypto.c` 可扩）
- `setuid/setgid`、sticky bit、`su`

**C2 信号**
- 最小集：`SIGINT SIGTERM SIGCHLD SIGKILL SIGHUP SIGSTOP SIGCONT SIGSEGV SIGQUIT`
- `sigaction` + `sigprocmask` + `sigpending` + 默认动作表
- 进程组 `pgrp`、会话 `session`、`setsid`

**C3 终端**
- tty 层 + line discipline：规范模式、回显、`^C`→SIGINT、`^Z`→SIGTSTP、`^D`→EOF
- 控制终端 `s_ttyvp` / `s_ttyp`，后台进程读 tty 收 SIGTTIN
- job control：`fg` `bg` `jobs` `kill %1`

**判据**：
- 普通用户 `cat /etc/spwd.db` → `Permission denied`
- `chmod 700` 生效、`umask 022` 生效
- Ctrl-C 能杀掉 `sleep 100`；Ctrl-Z 挂起 + `fg` 恢复
- `su` 切用户后 `uid` 变化

---

### 阶段 D · 存储：GEOM + UFS 血统（3 轮）

**D1 GEOM 化块设备**（你已经有 `blkdev_ops` + `blk_drivers[]` 优先级表，改造成本最低、架构收益最高）

```
disk(NVMe/virtio) → PART(GPT/MBR) → LABEL(gpt label) → FS(loongfs/UFS)
```
- 引入 `struct g_provider { name, sectorsize, mediasize, geom }` 与 `struct g_consumer`
- `geom taste`：新 provider 出现时自动尝试各 FS 的 `taste()` 挂载
- 收益：`gpart` `glabel` 语义成立，多分区、换盘、热插拔全部自然

**D2 磁盘格式升级**
- 块 4K → **8K**；三级间接块（direct 12 + single/double/triple）
- 超级块多副本（SBLOCK_UFS2 偏移），`fsck` 能重建
- `symlink` / `hardlink`
- 容量目标：**单文件 ≥200MB**，盘 ≥1GB
- 软更新（soft updates）**后置**，先做同步写 + `fsck`

**判据**：
- 1GB 镜像写 200MB 单文件成功
- `gpart show` / `geom` 看到 disk→part→fs 三层
- 断电重启后 `fsck` 修复并挂载
- 硬链接 `link` 后 `ls -l` 链接数正确

---

### 阶段 E · BSD 特色 API 与工具（2 轮）

这些是「一眼 BSD」的指纹，成本低、识别度高。

| 项 | 说明 |
|---|---|
| **sysctl 树** | `kern.ostype=LoongOS` `kern.osrelease` `kern.hostname` `hw.ncpu` `hw.physmem`，`sysctl -a` 全量可读 |
| **kqueue** | `kqueue/kevent`，先支持 `EVFILT_READ/EVFILT_WRITE/EVFILT_VNODE/EVFILT_TIMER` |
| **socket API** | 把 `net.c`/`tcp.c` 包一层 `socket/bind/listen/accept/connect/send/recv`（先只 AF_INET/TCP） |
| **`/rescue`** | 静态链接的 `sh ls cat ps mount fsck` 救援集 |
| **`periodic(8)`** | `/etc/periodic/{daily,weekly,monthly}` |
| **`cron`/`newsyslog`** | 最小实现 |
| **`uname -a`** | BSD 格式输出 |

**判据**：`sysctl kern.ostype` 返回 `LoongOS`；`kevent` 能等到 fd 可读；`socket()` 能 `curl` 一个 HTTP。

---

### 阶段 F · L3 血统：FreeBSD ABI（长期，北极星）

| 步 | 内容 | 判据 |
|---|---|---|
| F1 | FreeBSD ELF 品牌识别（`.note.tag` OSABI=FreeBSD）+ 独立 **sysvec 表**（FreeBSD arm64 编号） | 能识别 FreeBSD ELF 并拒绝 Linux ELF |
| F2 | 实现前 30 个 FreeBSD syscall（`exit read write open close getpid fcntl ioctl stat fstat getdirentries fork execve wait4 mmap munmap sigaction ...`） | **直接跑通一个 FreeBSD aarch64 静态二进制** |
| F3 | `struct stat` `termios` `sigaction` `dirent` 布局逐个对齐 | ABI 判据脚本 |
| F4 | 移植 FreeBSD libc（或 NetBSD libc） | 能链接出原生 FreeBSD 风格程序 |
| F5 | 跑 FreeBSD userland（`sh` `ls` `make`）| **这是终局判据** |

> F1/F2 是唯一能**客观**证明「BSD 血统」的东西。前面所有阶段都是为它铺路：没有信号、权限、终端、VFS，FreeBSD 的 `sh` 根本起不来。

---

## 四、优先级：为什么这么排

| 阶段 | BSD 化收益 | 工作量 | 风险 | 排序理由 |
|---|---|---|---|---|
| 0 名分 | 低（但免费） | 极低 | 无 | 顺手做 |
| **A 用户态化** | **极高** | 高 | 高 | **总闸门**：BSD 的一切都是用户态程序 |
| B 启动链 | 高（肉眼可判） | 中 | 中 | A 之后立刻能做，见效最快 |
| C 权限/信号/终端 | 高 | 中高 | 中 | 让 shell 真正可用（Ctrl-C/多用户） |
| D GEOM/UFS | 中高（架构纯度） | 高 | 高 | 你已有 `blkdev` 地基，改造成本低于重写 |
| E BSD API | 高（指纹） | 中 | 低 | 纯增量，不破坏现有 |
| F ABI 血统 | 极高（唯一客观判据） | 极高 | 极高 | 北极星，不能当第一站 |

**如果只有 2 轮时间，就做 0 + A 的 libc+syscall 部分。**
理由：`/bin/sh` 一旦跑在 EL0，你的系统性质就从「内核 demo」变成「操作系统」，这是质变点；其余都是量变。

---

## 五、低成本高味道清单（1～2 天可做完，先刷信心）

1. `LICENSE` → BSD-2-Clause，每文件头换
2. `uname -a` 输出 BSD 格式：`LoongOS 61.0-bsd0 #1: ... aarch64`
3. `/etc/defaults/rc.conf` + `/etc/rc.conf` 双层文件（先给 5 个变量）
4. `dmesg` 环形缓冲 + `/var/run/dmesg.boot`
5. `/etc/fstab` + `mount -a`（替换硬编码挂载）
6. `sysctl` 树先做 10 个节点（含 `kern.ostype`）
7. `master.passwd` 改 `$6$` sha512crypt + `pwd.db`/`spwd.db` 双库
8. `/bin/sh` 符号链接 + 保留内核 shell 作 `rescue` 过渡
9. `/rescue` 静态工具集目录骨架
10. `style(9)` 统一（clang-format 配置文件 `.clang-format` 固定 8 列 tab）

---

## 六、反面清单：不要做的事

| 别做 | 原因 | BSD 正解 |
|---|---|---|
| 抄 Linux `/proc` 全套语义 | BSD 的进程信息在 `sysctl kern.proc` 与 `libprocstat`，`/proc` 只是兼容层 | 保留 `/proc` 最小集，主入口给 sysctl |
| `epoll` / `io_uring` | 那是 Linux 血统 | `kqueue` |
| `systemd` unit / `/etc/init.d` | SysV 是 Linux 血统 | `/etc/rc.d` + rcorder |
| `udev` | | `devfs` + `make_dev()` 自动建节点 |
| 上 ZFS 撑场面 | 工作量爆炸，且不是"BSD 唯一"特征 | 先 UFS2 血统 |
| 为了"像"而重写 shell | oksh/pdksh 是 BSD 现成的 | 移植，别自造 |
| 现在就去啃 FreeBSD ABI | 前置全缺，必卡死 | 放阶段 F |

---

## 七、工程约束：双基线（关键）

BSD 化必然打破你现有的 `golden_behavior.txt`（29 条命令逐字基线）。硬扛「零扰动」会让这条路走不动。

**建议改成双基线**：

| 基线 | 用途 | 何时退役 |
|---|---|---|
| `golden_legacy.txt` | 现行 52 条 `cmd_*` 行为 | 阶段 A 完成后冻结为归档 |
| `golden_bsd.txt` | 新行为：`login:` 提示符、`/bin/sh` 管道、`rc.d` 排序、`sysctl -a` | 每阶段扩一条 |

每轮交付两份：`legacy 回归仍过` + `bsd 新判据全过`。这样既保住「不静默退化」的工程习惯，又允许结构升级。

---

## 八、一句话结论

**你现在缺的不是功能，是「用户态」。** 52 个命令住在内核里，等于把 BSD 的整个上层建筑抽掉了地基。
把 `/bin/sh` 迁到 EL0、补齐 syscall、然后顺次上 init/rc.d/getty/login，最后用 GEOM+UFS 换掉 1MB 内存盘、用 kqueue+sysctl+socket 补齐指纹——「趋近 BSD」这条路，真正的第一块砖是**阶段 A**，不是任何外观包装。
