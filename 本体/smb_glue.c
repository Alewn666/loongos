/* ============================================================================
 * smb_glue.c —— SMB2/SMB3 内核胶水（LoongOS）
 *
 * 职责：
 *   1) 把 Rust SMB 协议的传输回调接到内核 TCP 栈（tcp_connect/send/recv/close，
 *      net_dns_resolve 解析主机名或点分十进制，rtc_now 提供 NTLMv2 时间戳）；
 *   2) 提供 /smb VFS 挂载后端（只读：列目录 / 读文件 / stat），
 *      挂载后 `ls /smb`、`cat /smb/文件`、桌面访达与浏览器均可浏览 SMB 共享；
 *   3) 提供 `smb` shell 命令：mount/umount/ls/cat/get/put/rm/mkdir/rmdir/mv/
 *      stat/df/echo/info。刻意不写进 help / golden_behavior.txt。
 *
 * 约束：
 *   - 协议细节（方言/NTLMv2/签名/KDF）全部在 rust/smb.rs + rust/smb_crypto.rs；
 *     本文件只做传输与命令层，无密码学代码。
 *   - tcp_send 单次最多 1460 字节（TCP_MSS），这里按 1400 字节切片循环发。
 *   - 内核 .bss 预算紧张：本文件不放大缓冲（VFS 节点表 16 项，约 6KB）。
 * ==========================================================================*/
#include "loongos.h"
#include "fs.h"
#include "vfs.h"
#include "rtc.h"

/* ------------------------------ 小工具（无 libc） ------------------------------ */
static int s_streq(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == *b;
}

static void s_copy(char *d, int cap, const char *s)
{
    int i = 0;
    if (!d || cap <= 0) return;
    while (s && s[i] && i < cap - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}

static char *s_word(char **pp)
{
    char *p = *pp;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) { *pp = p; return 0; }
    char *w = p;
    while (*p && *p != ' ' && *p != '\t') p++;
    if (*p) { *p = 0; p++; }
    *pp = p;
    return w;
}

static void put_u64(u64 v)
{
    char b[24];
    int n = 0;
    if (v == 0) { kputc('0'); return; }
    while (v) { b[n++] = (char)('0' + (u64)(v % 10)); v /= 10; }
    while (n > 0) kputc(b[--n]);
}

static void put_i(int v)
{
    if (v < 0) { kputc('-'); put_u64((u64)(-v)); }
    else put_u64((u64)v);
}

static void put_hex4(u32 v)
{
    static const char hx[] = "0123456789abcdef";
    int sh;
    for (sh = 12; sh >= 0; sh -= 4) kputc(hx[(v >> sh) & 15u]);
}

static void print_err(const char *what, int r)
{
    kputs("[smb] ");
    kputs(what);
    kputs(": ");
    kputs(smb_strerror(r));
    kputs(" (code ");
    put_i(r);
    kputs(")\n");
}

/* ------------------------------ 传输回调 → 内核 TCP ------------------------------ */
static int smb_k_connect(const char *server, int port, int timeout_ms)
{
    u32 ip = 0;
    if (!server || !*server) return -1;
    if (net_dns_resolve(server, &ip) != 0) return -1;
    tcp_close();
    return tcp_connect(ip, (unsigned short)(port > 0 ? port : 445), timeout_ms);
}

static int smb_k_send(const unsigned char *buf, int len)
{
    int off = 0;
    while (off < len) {
        int chunk = len - off;
        if (chunk > 1400) chunk = 1400;          /* tcp_send 单次上限 TCP_MSS=1460 */
        int r = tcp_send(buf + off, chunk);
        if (r != chunk) return -1;
        off += r;
    }
    return len;
}

static int smb_k_recv(unsigned char *buf, int max, int timeout_ms)
{
    return tcp_recv(buf, max, timeout_ms);
}

static void smb_k_close(void)
{
    tcp_close();
}

static unsigned long long smb_k_now(void)
{
    return (unsigned long long)rtc_now();
}

static const struct SmbTransport g_smb_tp = {
    smb_k_connect, smb_k_send, smb_k_recv, smb_k_close, smb_k_now
};

static int g_smb_inited;
static int g_smb_session;       /* 会话已建立 */
static int g_smb_tree;          /* 树连接已建立 */

void smb_kernel_init(void)
{
    if (g_smb_inited) return;
    g_smb_inited = 1;
    smb_transport_set(&g_smb_tp);
}

/* ------------------------------ /smb VFS 后端（只读） ------------------------------ */
#define SMB_VN_MAX 16
struct smb_vnode {
    int used;
    char path[300];
    struct SmbStat st;
};
static struct smb_vnode g_smb_vn[SMB_VN_MAX];
static int g_smb_vn_rr;

static int smb_vfs_lookup(const char *rel, void **vh)
{
    char p[340];
    struct SmbStat st;
    if (!vh) return -1;
    if (!rel || !*rel) { s_copy(p, (int)sizeof p, "/"); }
    else { p[0] = '/'; s_copy(p + 1, (int)sizeof p - 1, rel); }
    if (smb_stat_path(p, &st) < 0) return -1;
    int idx = g_smb_vn_rr;
    g_smb_vn_rr = (g_smb_vn_rr + 1) % SMB_VN_MAX;
    struct smb_vnode *n = &g_smb_vn[idx];
    n->used = 1;
    s_copy(n->path, (int)sizeof n->path, p);
    n->st = st;
    *vh = (void *)n;
    return 0;
}

static int smb_vfs_stat(void *vh, struct vstat *st)
{
    struct smb_vnode *n = (struct smb_vnode *)vh;
    if (!n || !st) return -1;
    st->type = (u16)(n->st.is_dir ? FS_T_DIR : FS_T_FILE);
    st->mode = (u16)(n->st.is_dir ? 0755 : 0644);
    st->size = (u32)n->st.size;
    st->uid = 0;
    return 0;
}

static int smb_vfs_read(void *vh, u8 *buf, u32 cap)
{
    struct smb_vnode *n = (struct smb_vnode *)vh;
    if (!n || !buf) return -1;
    if (n->st.is_dir) return -1;
    int h = smb_file_open(n->path, 0);
    if (h < 0) return -1;
    u32 off = 0;
    while (off < cap) {
        u32 left = cap - off;
        int want = left > 2048 ? 2048 : (int)left;
        int r = smb_file_read(h, (unsigned long long)off, buf + off, want);
        if (r < 0) { smb_file_close(h); return -1; }
        if (r == 0) break;
        off += (u32)r;
    }
    smb_file_close(h);
    return (int)off;
}

struct smb_ls_ctx {
    void (*cb)(const char *, u16, u32, void *);
    void *arg;
};

static void smb_vfs_datacb(const char *name, int is_dir, unsigned long long size,
                           unsigned long long mtime, void *arg)
{
    struct smb_ls_ctx *c = (struct smb_ls_ctx *)arg;
    (void)mtime;
    if (c && c->cb) c->cb(name, (u16)(is_dir ? FS_T_DIR : FS_T_FILE), (u32)size, c->arg);
}

static void smb_vfs_listdir(void *vh, void (*cb)(const char *, u16, u32, void *), void *arg)
{
    struct smb_vnode *n = (struct smb_vnode *)vh;
    struct smb_ls_ctx c;
    if (!n || !cb) return;
    c.cb = cb;
    c.arg = arg;
    smb_list_dir(n->path, smb_vfs_datacb, &c);
}

static const struct vnode_ops g_smbfs_ops = {
    smb_vfs_lookup, smb_vfs_read, smb_vfs_listdir, smb_vfs_stat, "smbfs"
};

/* ------------------------------ 共享内路径规范化 ------------------------------ */
/* 把用户输入（可带 /smb 前缀）规整成共享内绝对路径；空串 → "/" */
static void smb_norm_arg(const char *in, char *out, int cap)
{
    if (!in || !*in) { s_copy(out, cap, "/"); return; }
    if (in[0] == '/' && in[1] == 's' && in[2] == 'm' && in[3] == 'b' &&
        (in[4] == '/' || in[4] == 0)) in += 4;
    if (*in == '/') { s_copy(out, cap, in); return; }
    out[0] = '/';
    s_copy(out + 1, cap - 1, in);
}

static int smb_need_tree(void)
{
    if (g_smb_tree) return 0;
    kputs("[smb] 还没连接共享：先 smb mount <主机> <共享> [用户] [口令] [域] [端口]\n");
    return -1;
}

static void smb_do_disconnect(void)
{
    if (vfs_mounted("/smb")) vfs_umount("/smb");
    if (g_smb_tree) { smb_tree_disconnect(); g_smb_tree = 0; }
    if (g_smb_session) { smb_session_logoff(); g_smb_session = 0; }
    smb_session_abort();
}

/* ------------------------------ 命令行子功能 ------------------------------ */
static void smb_ls_cb(const char *name, int is_dir, unsigned long long size,
                      unsigned long long mtime, void *arg)
{
    int *cnt = (int *)arg;
    (void)mtime;
    if (is_dir) {
        kputs("d  ");
        kputs(name);
        kputs("\n");
    } else {
        kputs("f  "); kputs(name);
        kputs("  "); put_u64(size); kputs("B\n");
    }
    if (cnt) (*cnt)++;
}

static void smb_print_time(unsigned long long t)
{
    char ts[40];
    if (t) { rtc_format((u64)t, ts, (u32)sizeof ts); kputs(ts); }
    else kputs("-");
}

static void smb_cmd_mount(char *p)
{
    char *host = s_word(&p);
    char *share = s_word(&p);
    char *user = s_word(&p);
    char *pass = s_word(&p);
    char *dom = s_word(&p);
    char *ports = s_word(&p);
    int port = 445;
    if (!host || !share) {
        kputs("用法: smb mount <主机> <共享> [用户] [口令] [域] [端口]\n");
        return;
    }
    if (ports && *ports) {
        int v = 0, n = 0;
        const char *q = ports;
        while (*q >= '0' && *q <= '9' && n < 5) { v = v * 10 + (*q - '0'); q++; n++; }
        if (*q || v <= 0 || v > 65535) {
            kputs("用法: 端口需为 1~65535\n");
            return;
        }
        port = v;
    }
    if (!user || s_streq(user, "-")) user = "";
    if (!pass || s_streq(pass, "-")) pass = "";
    if (!dom || s_streq(dom, "-")) dom = "";
    smb_do_disconnect();
    int r = smb_session_open(host, user, pass, dom, port, 8000);
    if (r < 0) { print_err("连接失败", r); return; }
    g_smb_session = 1;
    r = smb_tree_connect(share);
    if (r < 0) {
        print_err("连接共享失败", r);
        smb_session_abort();
        g_smb_session = 0;
        return;
    }
    g_smb_tree = 1;
    if (vfs_mounted("/smb")) vfs_umount("/smb");
    if (vfs_mount("/smb", &g_smbfs_ops, 0) == 0) {
        kputs("[smb] 已挂载到 /smb（可用 ls /smb、cat /smb/文件）\n");
    } else {
        kputs("[smb] 警告: /smb 挂载失败（VFS 槽已满）\n");
    }
    struct SmbInfo inf;
    if (smb_info(&inf) == 0) {
        kputs("[smb] 已连接 "); kputs(host); kputs("/"); kputs(share);
        kputs(" 工作组="); kputs(dom && *dom ? dom : "-");
        kputs(" 方言=0x"); put_hex4(inf.dialect);
        kputs(" 签名=");
        if (inf.signing_active) kputs(inf.signing_required ? "强制" : "开");
        else kputs("关");
        kputs(" 访客="); kputs(inf.guest ? "是" : "否");
        kputs("\n");
    }
}

static void smb_cmd_ls(char *p)
{
    char *a = s_word(&p);
    char norm[340];
    if (smb_need_tree() < 0) return;
    smb_norm_arg(a, norm, (int)sizeof norm);
    int cnt = 0;
    int r = smb_list_dir(norm, smb_ls_cb, &cnt);
    if (r < 0) { print_err("列目录失败", r); return; }
}

static void smb_cmd_cat(char *p)
{
    char *a = s_word(&p);
    char norm[340];
    unsigned char buf[512];
    if (smb_need_tree() < 0) return;
    if (!a || !*a) { kputs("用法: smb cat <共享内路径>\n"); return; }
    smb_norm_arg(a, norm, (int)sizeof norm);
    int h = smb_file_open(norm, 0);
    if (h < 0) { print_err("打开失败", h); return; }
    unsigned long long off = 0;
    int total = 0;
    char last = '\n';
    for (;;) {
        int n = smb_file_read(h, off, buf, (int)sizeof buf);
        if (n < 0) { smb_file_close(h); print_err("读取失败", n); return; }
        if (n == 0) break;
        int i;
        for (i = 0; i < n; i++) kputc((char)buf[i]);
        last = (char)buf[n - 1];
        off += (unsigned long long)n;
        total += n;
    }
    smb_file_close(h);
    if (total == 0 || last != '\n') kputc('\n');
}

static int smb_local_abs(const char *path)
{
    if (!path || path[0] != '/') {
        kputs("[smb] 本地路径需为绝对路径（以 / 开头）\n");
        return -1;
    }
    return 0;
}

static void smb_cmd_get(char *p)
{
    char *rarg = s_word(&p);
    char *larg = s_word(&p);
    char norm[340];
    unsigned char buf[1024];
    if (smb_need_tree() < 0) return;
    if (!rarg || !larg) { kputs("用法: smb get <共享内路径> <本地绝对路径>\n"); return; }
    if (smb_local_abs(larg) < 0) return;
    smb_norm_arg(rarg, norm, (int)sizeof norm);
    int h = smb_file_open(norm, 0);
    if (h < 0) { print_err("打开远程文件失败", h); return; }
    int ino = fs_lookup(larg);
    int created = 0;
    if (ino < 0) {
        ino = fs_createfile(larg);
        if (ino < 0) { smb_file_close(h); kputs("[smb] 建不了本地文件（父目录缺？）\n"); return; }
        created = 1;
    } else {
        if (fs_isdir(ino) > 0) { smb_file_close(h); kputs("[smb] 目标路径是目录\n"); return; }
        if (fs_setfile(ino, (const u8 *)"", 0) != 0) {
            smb_file_close(h); kputs("[smb] 清空本地文件失败（权限不够/盘满？）\n"); return;
        }
    }
    unsigned long long off = 0;
    u64 total = 0;
    int fail = 0;
    for (;;) {
        int n = smb_file_read(h, off, buf, (int)sizeof buf);
        if (n < 0) { print_err("读取远程文件失败", n); fail = 1; break; }
        if (n == 0) break;
        if (fs_append(ino, buf, (u32)n) != 0) {
            kputs("[smb] 写本地文件失败（盘满/权限不够？）\n");
            fail = 1;
            break;
        }
        off += (unsigned long long)n;
        total += (u64)n;
    }
    smb_file_close(h);
    if (fail) {
        if (created) fs_unlink(larg);
        return;
    }
    kputs("[smb] 已保存 "); kputs(larg); kputs("（");
    put_u64(total); kputs(" 字节）\n");
}

static void smb_cmd_put(char *p)
{
    char *larg = s_word(&p);
    char *rarg = s_word(&p);
    char norm[340];
    unsigned char buf[1024];
    if (smb_need_tree() < 0) return;
    if (!larg || !rarg) { kputs("用法: smb put <本地绝对路径> <共享内路径>\n"); return; }
    if (smb_local_abs(larg) < 0) return;
    int ino = fs_lookup(larg);
    if (ino < 0) { kputs("[smb] 本地文件不存在\n"); return; }
    if (fs_isdir(ino) > 0) { kputs("[smb] 本地路径是目录\n"); return; }
    smb_norm_arg(rarg, norm, (int)sizeof norm);
    int h = smb_file_open(norm, 2 | 4 | 8);   /* WRITE|CREATE|TRUNC */
    if (h < 0) { print_err("打开远程文件失败", h); return; }
    u32 off = 0;
    u64 total = 0;
    int fail = 0;
    for (;;) {
        int n = fs_readat(ino, off, buf, (u32)sizeof buf);
        if (n == FS_DENIED) { kputs("[smb] 权限不够：读不了这个本地文件\n"); fail = 1; break; }
        if (n < 0) { kputs("[smb] 读本地文件失败\n"); fail = 1; break; }
        if (n == 0) break;
        int w = 0;
        while (w < n) {
            int chunk = n - w;
            if (chunk > 1024) chunk = 1024;
            int r = smb_file_write(h, (unsigned long long)(off + (u32)w), buf + w, chunk);
            if (r < 0) { print_err("写远程文件失败", r); fail = 1; break; }
            if (r == 0) { kputs("[smb] 写远程文件返回 0\n"); fail = 1; break; }
            w += r;
        }
        if (fail) break;
        off += (u32)n;
        total += (u64)n;
    }
    if (!fail) (void)smb_file_flush(h);
    (void)smb_file_close(h);
    if (fail) return;
    kputs("[smb] 已上传 "); kputs(norm); kputs("（");
    put_u64(total); kputs(" 字节）\n");
}

static void smb_cmd_stat(char *p)
{
    char *a = s_word(&p);
    char norm[340];
    struct SmbStat st;
    if (smb_need_tree() < 0) return;
    if (!a || !*a) { kputs("用法: smb stat <共享内路径>\n"); return; }
    smb_norm_arg(a, norm, (int)sizeof norm);
    int r = smb_stat_path(norm, &st);
    if (r < 0) { print_err("stat 失败", r); return; }
    kputs("[smb] "); kputs(norm);
    kputs(" 类型="); kputs(st.is_dir ? "目录" : "文件");
    kputs(" 大小="); put_u64(st.size); kputs(" 字节");
    kputs(" 修改="); smb_print_time(st.mtime);
    kputs("\n");
}

static void smb_cmd_df(char *p)
{
    char *a = s_word(&p);
    char norm[340];
    unsigned long long total = 0, avail = 0;
    if (smb_need_tree() < 0) return;
    smb_norm_arg(a, norm, (int)sizeof norm);
    int r = smb_fs_space(norm, &total, &avail);
    if (r < 0) { print_err("查询共享空间失败", r); return; }
    kputs("[smb] 总空间 "); put_u64(total); kputs(" 字节（");
    put_u64(total / (1024ull * 1024ull)); kputs(" MiB）  可用 ");
    put_u64(avail); kputs(" 字节（");
    put_u64(avail / (1024ull * 1024ull)); kputs(" MiB）\n");
}

static void smb_cmd_simple(char *p, const char *label, int which)
{
    char *a = s_word(&p);
    char *b = s_word(&p);
    char n1[340], n2[340];
    if (smb_need_tree() < 0) return;
    if (!a || !*a) { kputs("用法不对："); kputs(label); kputs("\n"); return; }
    smb_norm_arg(a, n1, (int)sizeof n1);
    int r;
    if (which == 0) r = smb_file_delete(n1);
    else if (which == 1) r = smb_dir_mkdir(n1);
    else if (which == 2) r = smb_dir_rmdir(n1);
    else {
        if (!b || !*b) { kputs("用法: smb mv <旧路径> <新路径>\n"); return; }
        smb_norm_arg(b, n2, (int)sizeof n2);
        r = smb_file_rename(n1, n2);
    }
    if (r < 0) { print_err(label ? label : "操作失败", r); return; }
    kputs("[smb] 完成\n");
}

static void smb_cmd_info(void)
{
    struct SmbInfo inf;
    if (!g_smb_session) { kputs("[smb] 当前未连接\n"); return; }
    if (smb_info(&inf) < 0) { kputs("[smb] 读取会话信息失败\n"); return; }
    kputs("[smb] 服务器="); kputs((const char *)inf.server);
    kputs(" 共享="); kputs((const char *)inf.share);
    kputs(" 方言=0x"); put_hex4(inf.dialect);
    kputs(" 签名=");
    if (inf.signing_active) kputs(inf.signing_required ? "强制" : "开");
    else kputs("关");
    kputs(" 访客="); kputs(inf.guest ? "是" : "否");
    kputs(" 读块="); kputdec(inf.max_read);
    kputs(" 写块="); kputdec(inf.max_write);
    kputs("\n");
    kputs("[smb] 会话号=0x"); put_hex4((u32)(inf.session_id >> 32));
    put_hex4((u32)(inf.session_id & 0xffffffffu));
    kputs(" 树号="); kputdec(inf.tree_id);
    kputs(" 挂载点="); kputs(vfs_mounted("/smb") ? "/smb" : "未挂载");
    kputs("\n");
}

/* ------------------------------ smb 命令入口 ------------------------------ */
void cmd_smb(char *args)
{
    char *p = args ? args : "";
    char *sub;
    smb_kernel_init();
    sub = s_word(&p);
    if (!sub || s_streq(sub, "help")) {
        kputs("smb 子命令：\n");
        kputs("  smb mount <主机> <共享> [用户] [口令] [域] [端口]  建立 SMB2/3 会话并挂载 /smb\n");
        kputs("    访客登录：用户/口令/域用 - 占位（如 smb mount 10.0.2.2 public - - - 1445）\n");
        kputs("  smb umount                                   断开并卸载 /smb\n");
        kputs("  smb ls [路径]                                列共享目录\n");
        kputs("  smb cat <路径>                               显示共享文件\n");
        kputs("  smb get <远端路径> <本地绝对路径>            下载到本地内存盘\n");
        kputs("  smb put <本地绝对路径> <远端路径>            上传到共享\n");
        kputs("  smb rm/mkdir/rmdir <路径>                    删除/建目录/删目录\n");
        kputs("  smb mv <旧路径> <新路径>                     重命名/移动\n");
        kputs("  smb stat <路径> | smb df [路径]              元数据 / 共享空间\n");
        kputs("  smb echo | smb info                          保活测试 / 会话信息\n");
        kputs("挂载后也可直接用 ls /smb、cat /smb/文件 访问。\n");
        return;
    }
    if (s_streq(sub, "mount") || s_streq(sub, "login")) { smb_cmd_mount(p); return; }
    if (s_streq(sub, "umount") || s_streq(sub, "logout") || s_streq(sub, "disconnect")) {
        if (!g_smb_session && !vfs_mounted("/smb")) { kputs("[smb] 当前未连接\n"); return; }
        smb_do_disconnect();
        kputs("[smb] 已断开并卸载 /smb\n");
        return;
    }
    if (s_streq(sub, "ls"))   { smb_cmd_ls(p); return; }
    if (s_streq(sub, "cat"))  { smb_cmd_cat(p); return; }
    if (s_streq(sub, "get"))  { smb_cmd_get(p); return; }
    if (s_streq(sub, "put"))  { smb_cmd_put(p); return; }
    if (s_streq(sub, "stat")) { smb_cmd_stat(p); return; }
    if (s_streq(sub, "df"))   { smb_cmd_df(p); return; }
    if (s_streq(sub, "rm"))   { smb_cmd_simple(p, "smb rm <路径>", 0); return; }
    if (s_streq(sub, "mkdir")){ smb_cmd_simple(p, "smb mkdir <路径>", 1); return; }
    if (s_streq(sub, "rmdir")){ smb_cmd_simple(p, "smb rmdir <路径>", 2); return; }
    if (s_streq(sub, "mv") || s_streq(sub, "rename")) {
        smb_cmd_simple(p, "smb mv <旧路径> <新路径>", 3); return;
    }
    if (s_streq(sub, "echo")) {
        if (smb_need_tree() < 0) return;
        int r = smb_echo();
        if (r < 0) { print_err("echo 失败", r); return; }
        kputs("[smb] echo ok\n");
        return;
    }
    if (s_streq(sub, "info")) { smb_cmd_info(); return; }
    kputs("[smb] 未知子命令: "); kputs(sub); kputs("（smb help 看用法）\n");
}
