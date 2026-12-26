# SMB2/SMB3 客户端全面支持 · 阶段报告（2026-12-26）

## 1. 目标与结论

需求：「增加对 smb 的全面支持」。旧内核只有 HTTP(S) 浏览 / `wget`，没有任何 SMB 能力，无法访问 NAS 与 Windows/Samba 共享。

本轮在既有 Rust 网络栈（`rust/net.rs` 的最小网络栈、`rust/tcp.rs` 的真实 TCP 状态机）之上，**从零实现 SMB2/SMB3 客户端**（不链接 libsmbclient / Samba 库），并完成内核命令、VFS 挂载、守卫测试与 QEMU 真内核验收：

- 协议覆盖 **SMB 2.0.2 / 2.1 / 3.0 / 3.0.2 / 3.1.1** 五档方言，全部在真实 Samba 4.19.5 上通过；
- 认证 **NTLMv2**（含访客/匿名空凭据走完整 NTLMSSP Type1/2/3 流程），**签名** SMB 2.x HMAC-SHA256 与 SMB 3.x AES-CMAC / SMB 3.1.1 KDF，**预认证哈希** SMB 3.1.1 链式 SHA-512；
- 文件操作：打开/读/写/刷新/关闭、stat、删除、重命名、mkdir、rmdir、目录枚举、共享空间查询、echo 保活；
- 内核接入：`smb` 命令 16 个子命令（`mount/umount/ls/cat/get/put/stat/df/rm/mkdir/rmdir/mv/echo/info/help/login`），挂载后经 VFS 在 `/smb` 暴露只读文件系统，可被 `ls`、`cat`、访达与浏览器使用；
- 守卫：`test_smb_host.c` 17/17（第 19 组宿主守卫，进 `rust/build_rust.sh` fail fast），`test_smb.py` 37/37（QEMU 真内核 + 宿主临时 Samba），行为黄金基线逐字不变，既有回归子集全过；
- 预算：内核上界余量 **828.0 KB（847,872 B）充裕 OK**；`kernel.elf` 单文件仍是全部内核代码，未新增任何外部运行时依赖。

## 2. 新增文件与改动

| 文件 | 行数/规模 | 作用 |
|---|---|---|
| `rust/smb_crypto.rs` | 840 行，新增 | MD4 / MD5 / HMAC-MD5 / SHA-256 / HMAC-SHA256 / SHA-512 / AES-128 / AES-CMAC / SP800-108 KDF / NTLMv2；C ABI `smb_md4 / smb_md5 / smb_hmac_md5 / smb_hmac_sha256 / smb_sha512 / smb_aes_cmac / smb_kdf / smb_ntlmv2_proof` |
| `rust/smb.rs` | 1,770 行，新增 | SMB2/SMB3 客户端核心；导出 `smb_transport_set / smb_session_abort / smb_session_open / smb_tree_connect / smb_tree_disconnect / smb_session_logoff / smb_echo / smb_file_open / smb_file_read / smb_file_write / smb_file_flush / smb_file_close / smb_stat_path / smb_file_delete / smb_dir_mkdir / smb_dir_rmdir / smb_file_rename / smb_fs_space / smb_list_dir / smb_info / smb_strerror` |
| `smb_glue.c` | 595 行，新增 | 内核传输回调（TCP/DNS/RTC）、`/smb` 只读 VFS 后端、`cmd_smb` 全套子命令 |
| `test_smb_host.c` | 143 行，新增 | 17 项密码学标准向量宿主单测（第 19 组守卫） |
| `test_smb.py` | 367 行，新增 | QEMU 真内核 37 项验收（SMB 3.1.1 全功能 / VFS / 访客 / 错误口令 / 方言回归） |
| `rust/lib.rs` | 修改 | 模块声明与 re-export 新增 `smb_crypto`、`smb` |
| `rust/build_rust.sh` | 修改 | 模块注释 19→21；构建 `libsmb_host.a`；接入第 19 组宿主单测守卫 |
| `loongos.h` | 修改 | SMB 结构体与函数声明、`smb_kernel_init` / `cmd_smb` / `kputc` |
| `kernel.c` | 修改 | 导出 `kputc(char)`；`CMDS[]` 登记 `smb`（不进 `help`，保持 29 条行为基线逐字不变） |
| `build.sh` | 修改 | `KERN_SRCS` 追加 `smb_glue.c`；模块计数 21 |
| `docs/测试手册.md` | 修改 | 第 19 组宿主守卫说明；L3 表登记 `test_smb.py` 及依赖/触发条件 |
| `check.sh` | 修改 | L3 清单登记 `test_smb.py`（缺 samba/root 时自动 SKIP 退出 0） |
| `README.md` | 修改 | 功能表「网络」行补 SMB；文末新增 SMB 支持章节与边界 |
| `bss_budget.txt` | 自动更新 | 余量 847,872 B，上界 `0x40231000` |

## 3. 协议实现要点（踩过的坑，均已修正并留在代码/测试里）

1. **SMB 3.1.1 NEGOTIATE 预认证上下文布局**：`SMB2_PREAUTH_INTEGRITY_CAPABILITIES` 为 `ContextType(2) DataLength(2) Reserved(4) HashAlgorithmCount(2) SaltLength(2) HashAlgorithms(2) Salt(32)`。漏掉 4 字节 `Reserved` 时 Samba 直接报 `NT_STATUS_SMB_NO_PREAUTH_INTEGRITY_HASH_OVERLAP`。代码中上下文自 `body[48]` 起，总长 46 字节补 2 字节对齐，交换长度 96。
2. **SMB 3.1.1 预认证哈希是链式的**：`H = SHA512(H || message)`（初值 64 个 0 字节），不是流式拼接；且**最终 SESSION_SETUP 成功响应不计入哈希**（Samba 在发出该响应前就以包含 Type3 请求的哈希推导签名密钥，与 impacket 行为一致）。
3. **NTLMv2 Type3 头布局**（MS-NLMP 2.2.1.3）：`out[12..20]` LmChallengeResponse、`[20..28]` NtChallengeResponse、`[28..36]` Domain、`[36..44]` User、`[44..52]` Workstation、`[52..60]` EncryptedRandomSessionKey（全 0）、`[60..64]` NegotiateFlags、`[64..72]` Version（WithVersion 时）、`[72..88]` MIC（仅当服务端 TargetInfo 含时间戳 AV_PAIR 时携带）；MIC = HMAC_MD5(SessionBaseKey, Type1 || Type2 || Type3(MIC=0))。
4. **访客/匿名**：不发送空安全缓冲（Samba 判 `NT_STATUS_INVALID_PARAMETER`），统一走完整 Type1/2/3 空用户名口令流程；Samba `map to guest = Bad User` 返回 `IS_GUEST` 且 `signing_active=false`。
5. **空名 CREATE**：即便 `NameLength=0`，Samba `verify_sizes` 仍要求动态区至少 1 字节，`raw_create` 在空名时补 1 字节并保持 `body_len = 56 + dyn_len`。
6. **`FileFsFullSizeInformation` 字段序**：TotalAllocationUnits@0、CallerAvailableAllocationUnits@8、ActualAvailableAllocationUnits@16、SectorsPerAllocationUnit@24、BytesPerSector@28。
7. **签名密钥推导**：SMB 2.x 直接用 SessionKey（HMAC-SHA256 截 16B）；SMB 3.0/3.0.2 `KDF(SessionKey, "SMB2AESCMAC\0", "SmbSign\0")` + AES-CMAC；SMB 3.1.1 `KDF(SessionKey, "SMBSigningKey\0", PreauthIntegrityHash)` + AES-CMAC。
8. **传输分片**：`tcp_send` 单次上限 MSS 1460，`smb_glue.c` 按 1400 字节切片循环发送；`smb_k_connect` 先 `tcp_close()` 再建连，DNS 与 IP 字面量都支持。

## 4. 命令与 VFS 用法

```sh
net dhcp                                             # 先拿到网络（slirp 下 10.0.2.15）
smb mount 10.0.2.2 secure smbuser SmbPass123 TESTGRP # 主机 共享 [用户 口令 域] [端口]
smb mount 10.0.2.2 public - - - 1445                 # 访客/空凭据（- 占位）
smb ls / ; smb cat /secret.txt ; smb stat /secret.txt
smb get /secret.txt /home/s.txt                      # 下载并流式落盘
smb put /home/a.txt /up.txt                          # 上传（CREATE|TRUNC）
smb mkdir /qdir ; smb mv /a.txt /qdir/b.txt ; smb rm /x ; smb rmdir /qdir
smb df ; smb echo ; smb info ; smb umount
ls /smb ; cat /smb/secret.txt                        # VFS 挂载点（只读）
```

- `smb mount` 成功后 `smb_glue.c` 调 `vfs_mount("/smb", &g_smbfs_ops, 0)`；`smb umount` 先 `vfs_umount("/smb")` 再断开树/登出。
- `smb` 仅由 `cmd_smb` 懒初始化传输（`smb_kernel_init()` 幂等），不进启动流程，启动日志与 29 条行为基线逐字不变。
- `smb` 不写进 `help`，`golden_behavior.txt` 无需改。

## 5. 验证结果

| 判据 | 结果 |
|---|---|
| `test_smb_host.c`（密码学标准向量） | **17/17 PASS**（MD4/MD5/HMAC/SHA-512/AES-CMAC/KDF/NTLMv2） |
| `sh rust/build_rust.sh` | **19 组宿主单测 + 17 组 C vs Rust 逐字节差分 ALL PASS** |
| `sh build.sh` | PASS；`内核上界 = 0x40231000`、**余量 828.0 KB (847872 B) 充裕 OK** |
| `python3 test_smb.py`（QEMU 真内核 + Samba 4.19.5） | **37/37 PASS**：SMB 3.1.1 mount/方言签名与访客信息/ls/cat/VFS `/smb` ls+cat/stat/get（内容逐字节）/put（远端逐字节）/mkdir/mv/stat 大小/df/echo/info/rm/rmdir/已删不可列/umount/umount 后不可见/访客登录+列+读/错误口令 code -4 且不残留会话/SMB 2.0.2 与 SMB 3.0 方言各 4 项冒烟 |
| 宿主独立集成（`/tmp` 临时程序，同套 SMB 栈） | SMB 3.1.1 全功能、2.0.2/2.1/3.0/3.0.2/3.1.1 方言矩阵、访客、错误口令全部 PASS；空间 134,145,380,352 / 可用 120,730,947,584 与 `statvfs` 量级一致 |
| `python3 test_behavior.py --compare golden_behavior.txt` | **✅ 逐字一致**（启动日志 + 29 条命令输出全部相同） |
| 既有回归子集 | `test_nic.py` 8/8、`test_keyboard_ux.py` 114/114、`test_browser.py` 53/53、`test_macdesktop.py` 10/10、`test_desktop_apps.py` 29/29、`test_office.py` 48/48 全部 PASS |
| `sh build_iso.sh` + `test_iso_boot.py` | ISO 27,314,176 B，md5 `2e8c818e09711d8d6e501eb9f26828c2`；ISO 冒烟 **12/12 PASS** |

## 6. 边界（明确未做，避免误期待）

- 仅 **NTLMv2**（含访客空凭据）：不支持 Kerberos、NTLMv1、SMB1/CIFS；
- 不支持 SMB3 共享加密（`EncryptData`）、多通道、集群/持续可用、目录变更通知、符号链接与 NTFS ADS 流；
- 主机名解析仅走内核 DNS（需先 `net dhcp`），不支持 NetBIOS 名称服务/广播；
- 读写为同步阻塞、单次 ≤64KB 分块；`smb` 是单会话全局状态（同时只能挂一个共享）；
- `/smb` 是**只读** VFS 挂载（满足 `ls`/`cat`/访达/浏览器读取），写入走 `smb put / mkdir / mv / rm / rmdir`；
- 不支持随机定位写（Write 用追加/覆盖语义，上传用 CREATE|TRUNC 整文件覆盖）；
- 无 SMB 共享浏览枚举（`smb mount` 需显式给出共享名）。

## 7. 复现

```sh
cd 本体
sh build.sh                 # L0 构建 + 三道守卫
sh rust/build_rust.sh       # 19 组宿主单测 + 17 组差分
python3 test_smb.py         # 需 root + smbd/smbpasswd（Ubuntu: samba samba-common-bin）
python3 test_behavior.py --compare golden_behavior.txt
```

`test_smb.py` 自建临时用户 `smbuser`、临时配置与分享目录（`tempfile.mkdtemp` 0755），`smbd --foreground --no-process-group` 绑定 `127.0.0.1:1445` 并以 `start_new_session=True` 隔离进程组（避免 Samba 退出信号波及测试进程），结束自动停止 smbd 并清理临时目录；缺依赖或无 root 时打印 `[SKIP]` 以 0 退出，可直接登记进 `check.sh`。
