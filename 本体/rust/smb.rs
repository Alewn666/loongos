/* ============================================================================
 * rust/smb.rs —— SMB2 / SMB3 客户端协议核心（LoongOS）
 *
 * 覆盖范围：
 *   - 方言协商：SMB 2.0.2 / 2.1 / 3.0 / 3.0.2 / 3.1.1（含 3.1.1 预认证完整性哈希）
 *   - 认证：NTLMv2（NTLMSSP Type1/2/3，含 MIC / AV_PAIR / 时间戳回放保护）、匿名/访客
 *   - 签名：SMB 2.x HMAC-SHA256；SMB 3.0/3.0.2 AES-CMAC（SP800-108 KDF）；
 *           SMB 3.1.1 AES-CMAC（预认证哈希作为 KDF 上下文）；请求签名 + 响应验签
 *   - 树连接 / 断开、会话注销、ECHO
 *   - 文件：打开/读取/写入/刷新/关闭、stat、删除、重命名
 *   - 目录：创建/删除/枚举（FileIdBothDirectoryInformation，UTF-16 名称转 UTF-8）
 *   - 共享空间：FileFsFullSizeInformation
 * 传输层由 C 回调注入（smb_transport_set）：connect/send/recv/close/now_unix，
 * 因此内核里走 TCP，宿主单测里可注入内存假服务端。
 * ==========================================================================*/
#![allow(dead_code)]

use core::cell::UnsafeCell;
use core::ffi::{c_char, c_int, c_void};
use crate::KernelCell;
use crate::smb_crypto::*;

/* ------------------------------ 错误码 ------------------------------ */
const SMB_E_IO: i32 = -1;
const SMB_E_NET: i32 = -2;
const SMB_E_PROTO: i32 = -3;
const SMB_E_AUTH: i32 = -4;
const SMB_E_ACCESS: i32 = -5;
const SMB_E_NOENT: i32 = -6;
const SMB_E_EXIST: i32 = -7;
const SMB_E_NOTDIR: i32 = -8;
const SMB_E_ISDIR: i32 = -9;
const SMB_E_NOSPC: i32 = -10;
const SMB_E_UNSUPPORTED: i32 = -11;
const SMB_E_SHARE: i32 = -12;
const SMB_E_TOO_MANY: i32 = -13;
const SMB_E_INVAL: i32 = -14;
const SMB_E_TIMEOUT: i32 = -15;
const SMB_E_NOTEMPTY: i32 = -16;
const SMB_E_SHARE_BUSY: i32 = -17;

/* ------------------------------ 协议常量 ------------------------------ */
const CMD_NEGOTIATE: u16 = 0x0000;
const CMD_SESSION_SETUP: u16 = 0x0001;
const CMD_LOGOFF: u16 = 0x0002;
const CMD_TREE_CONNECT: u16 = 0x0003;
const CMD_TREE_DISCONNECT: u16 = 0x0004;
const CMD_CREATE: u16 = 0x0005;
const CMD_CLOSE: u16 = 0x0006;
const CMD_FLUSH: u16 = 0x0007;
const CMD_READ: u16 = 0x0008;
const CMD_WRITE: u16 = 0x0009;
const CMD_ECHO: u16 = 0x000D;
const CMD_QUERY_DIRECTORY: u16 = 0x000E;
const CMD_QUERY_INFO: u16 = 0x0010;
const CMD_SET_INFO: u16 = 0x0011;

const FLAG_SIGNED: u32 = 0x00000008;

const STATUS_SUCCESS: u32 = 0x00000000;
const STATUS_PENDING: u32 = 0x00000103;
const STATUS_BUFFER_OVERFLOW: u32 = 0x80000005;
const STATUS_NO_MORE_FILES: u32 = 0x80000006;
const STATUS_MORE_PROCESSING_REQUIRED: u32 = 0xC0000016;
const STATUS_END_OF_FILE: u32 = 0xC0000011;
const STATUS_NO_SUCH_FILE: u32 = 0xC000000F;
const STATUS_OBJECT_NAME_NOT_FOUND: u32 = 0xC0000034;
const STATUS_OBJECT_PATH_NOT_FOUND: u32 = 0xC000003A;
const STATUS_OBJECT_NAME_COLLISION: u32 = 0xC0000035;
const STATUS_ACCESS_DENIED: u32 = 0xC0000022;
const STATUS_LOGON_FAILURE: u32 = 0xC000006D;
const STATUS_BAD_NETWORK_NAME: u32 = 0xC00000CC;
const STATUS_NETWORK_NAME_DELETED: u32 = 0xC00000C9;
const STATUS_SHARING_VIOLATION: u32 = 0xC0000043;
const STATUS_FILE_IS_A_DIRECTORY: u32 = 0xC00000BA;
const STATUS_NOT_A_DIRECTORY: u32 = 0xC0000103;
const STATUS_DIRECTORY_NOT_EMPTY: u32 = 0xC0000101;
const STATUS_DISK_FULL: u32 = 0xC000007F;
const STATUS_INVALID_PARAMETER: u32 = 0xC000000D;
const STATUS_NOT_SUPPORTED: u32 = 0xC00000BB;
const STATUS_USER_SESSION_DELETED: u32 = 0xC0000203;
const STATUS_INVALID_HANDLE: u32 = 0xC0000008;
const STATUS_INFO_LENGTH_MISMATCH: u32 = 0xC0000004;
const STATUS_UNSUCCESSFUL: u32 = 0xC0000001;
const STATUS_INSUFFICIENT_RESOURCES: u32 = 0xC000009A;

const DIALECT_202: u16 = 0x0202;
const DIALECT_210: u16 = 0x0210;
const DIALECT_300: u16 = 0x0300;
const DIALECT_302: u16 = 0x0302;
const DIALECT_311: u16 = 0x0311;

const SMB2_NEGOTIATE_SIGNING_ENABLED: u16 = 0x0001;
const SMB2_NEGOTIATE_SIGNING_REQUIRED: u16 = 0x0002;
const SMB2_SESSION_FLAG_IS_GUEST: u16 = 0x0001;
const SMB2_SESSION_FLAG_IS_NULL: u16 = 0x0002;
const SMB2_SESSION_FLAG_ENCRYPT_DATA: u16 = 0x0004;
const SMB2_SHAREFLAG_ENCRYPT_DATA: u32 = 0x00000800;

/* 访问掩码 / 处置 / 选项 */
const ACC_READ: u32 = 0x00120089;      /* SYNCHRONIZE|READ_CONTROL|READ_EA|READ_ATTR|READ_DATA */
const ACC_WRITE: u32 = 0x0012019F;     /* 上者 + WRITE_DATA|APPEND|WRITE_EA|WRITE_ATTR */
const ACC_LIST: u32 = 0x00100081;      /* SYNCHRONIZE|LIST_DIRECTORY|READ_ATTR */
const ACC_DELETE: u32 = 0x00110080;    /* SYNCHRONIZE|DELETE|READ_ATTR */
const ACC_RENAME: u32 = 0x00110180;    /* SYNCHRONIZE|DELETE|WRITE_ATTR|READ_ATTR */

const DISP_OPEN: u32 = 1;
const DISP_CREATE: u32 = 2;
const DISP_OPEN_IF: u32 = 3;
const DISP_OVERWRITE_IF: u32 = 5;

const OPT_DIRECTORY: u32 = 0x00000001;
const OPT_NON_DIRECTORY: u32 = 0x00000040;

const ATTR_DIRECTORY: u32 = 0x00000010;
const ATTR_NORMAL: u32 = 0x00000080;

/* NTLM 协商标志 */
const NTLM_FLAGS: u32 = 0x00000001 /*UNICODE*/ | 0x00000004 /*REQUEST_TARGET*/
    | 0x00000010 /*SIGN*/ | 0x00000200 /*NTLM*/
    | 0x00008000 /*ALWAYS_SIGN*/ | 0x00080000 /*EXTENDED_SESSIONSECURITY*/
    | 0x00800000 /*TARGET_INFO*/ | 0x02000000 /*VERSION*/
    | 0x20000000 /*128*/ | 0x80000000 /*56*/;

const MAX_PATH: usize = 384;
const MAX_U16: usize = 1024;      /* 路径 UTF-16LE 最大字节数 */
const RX_CAP: usize = 16384;
const TX_CAP: usize = 8192;
const MAX_HANDLES: usize = 4;
const READ_CHUNK: usize = 2048;
const WRITE_CHUNK: usize = 1024;
const DIR_BUF_LEN: u32 = 3000;

/* ------------------------------ C ABI 结构 ------------------------------ */
#[repr(C)]
pub struct SmbTransport {
    pub connect: Option<extern "C" fn(*const c_char, c_int, c_int) -> c_int>,
    pub send: Option<extern "C" fn(*const u8, c_int) -> c_int>,
    pub recv: Option<extern "C" fn(*mut u8, c_int, c_int) -> c_int>,
    pub close: Option<extern "C" fn()>,
    pub now_unix: Option<extern "C" fn() -> u64>,
}
const TP_ZERO: SmbTransport = SmbTransport {
    connect: None, send: None, recv: None, close: None, now_unix: None,
};

#[repr(C)]
pub struct SmbInfo {
    pub dialect: u16,
    pub signing_active: u32,
    pub signing_required: u32,
    pub guest: u32,
    pub encrypt_required: u32,
    pub session_id: u64,
    pub tree_id: u32,
    pub max_read: u32,
    pub max_write: u32,
    pub server: [u8; 128],
    pub share: [u8; 64],
}
impl SmbInfo {
    const ZERO: Self = SmbInfo {
        dialect: 0, signing_active: 0, signing_required: 0, guest: 0, encrypt_required: 0,
        session_id: 0, tree_id: 0, max_read: 0, max_write: 0,
        server: [0; 128], share: [0; 64],
    };
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct SmbStat {
    pub is_dir: c_int,
    pub size: u64,
    pub alloc: u64,
    pub attrs: u32,
    pub mtime: u64,
    pub ctime: u64,
}
const STAT_ZERO: SmbStat = SmbStat { is_dir: 0, size: 0, alloc: 0, attrs: 0, mtime: 0, ctime: 0 };

#[repr(C)]
pub struct SmbShare {
    pub name: [u8; 80],
    pub share_type: u32,
    pub comment: [u8; 160],
}
impl SmbShare {
    const ZERO: Self = SmbShare { name: [0; 80], share_type: 0, comment: [0; 160] };
}

pub type SmbDirCb = extern "C" fn(*const c_char, c_int, u64, u64, *mut c_void);

/* ------------------------------ 静态状态 ------------------------------ */
#[derive(Clone, Copy)]
struct FileHandle {
    used: bool,
    fid: [u8; 16],
}
const HANDLE_ZERO: FileHandle = FileHandle { used: false, fid: [0; 16] };

#[derive(Clone, Copy)]
struct SmbSession {
    connected: bool,
    session_open: bool,
    tree_open: bool,
    dialect: u16,
    security_mode: u16,
    signing_required: bool,
    signing_active: bool,
    guest: bool,
    encrypt_required: bool,
    session_id: u64,
    tree_id: u32,
    msg_id: u64,
    credits: u32,
    max_read: u32,
    max_write: u32,
    max_transact: u32,
    session_key: [u8; 16],
    signing_key: [u8; 16],
    preauth_track: bool,
    preauth: [u8; 64],
    share_type: u8,
    share_flags: u32,
    tree_cap: u32,
    rx_len: usize,
    rx_status: u32,
    handles: [FileHandle; MAX_HANDLES],
    rng: u64,
    server: [u8; 128],
    share: [u8; 64],
}

impl SmbSession {
    const fn new() -> Self {
        SmbSession {
            connected: false, session_open: false, tree_open: false,
            dialect: 0, security_mode: 0, signing_required: false, signing_active: false,
            guest: false, encrypt_required: false, session_id: 0, tree_id: 0, msg_id: 0,
            credits: 0, max_read: 0, max_write: 0, max_transact: 0,
            session_key: [0; 16], signing_key: [0; 16],
            preauth_track: false, preauth: [0u8; 64],
            share_type: 0, share_flags: 0, tree_cap: 0,
            rx_len: 0, rx_status: 0,
            handles: [HANDLE_ZERO; MAX_HANDLES],
            rng: 0, server: [0; 128], share: [0; 64],
        }
    }
}

static TP: KernelCell<SmbTransport> = KernelCell(UnsafeCell::new(TP_ZERO));
static SESS: KernelCell<SmbSession> = KernelCell(UnsafeCell::new(SmbSession::new()));
static TXBUF: KernelCell<[u8; TX_CAP]> = KernelCell(UnsafeCell::new([0u8; TX_CAP]));
static RXBUF: KernelCell<[u8; RX_CAP]> = KernelCell(UnsafeCell::new([0u8; RX_CAP]));

#[inline(always)]
unsafe fn sess() -> &'static mut SmbSession { &mut *SESS.0.get() }
#[inline(always)]
unsafe fn tx() -> &'static mut [u8; TX_CAP] { &mut *TXBUF.0.get() }
#[inline(always)]
unsafe fn rx() -> &'static mut [u8; RX_CAP] { &mut *RXBUF.0.get() }

/* ------------------------------ 基础工具 ------------------------------ */
#[inline(always)]
fn rdu16(p: &[u8]) -> u16 { (p[0] as u16) | ((p[1] as u16) << 8) }
#[inline(always)]
fn putu16(p: &mut [u8], v: u16) { p[0] = v as u8; p[1] = (v >> 8) as u8; }
#[inline(always)]
fn rdu32(p: &[u8]) -> u32 {
    (p[0] as u32) | ((p[1] as u32) << 8) | ((p[2] as u32) << 16) | ((p[3] as u32) << 24)
}
#[inline(always)]
fn putu32(p: &mut [u8], v: u32) {
    p[0] = v as u8; p[1] = (v >> 8) as u8; p[2] = (v >> 16) as u8; p[3] = (v >> 24) as u8;
}
#[inline(always)]
fn rdu64(p: &[u8]) -> u64 { rd64le(p) }
#[inline(always)]
fn putu64(p: &mut [u8], v: u64) { put64le(p, v); }

unsafe fn cstr_slice<'a>(p: *const c_char) -> &'a [u8] {
    if p.is_null() { return &[]; }
    let mut n = 0usize;
    while n < 1024 && *p.add(n) != 0 { n += 1; }
    core::slice::from_raw_parts(p as *const u8, n)
}

fn copy_into(dst: &mut [u8], src: &[u8]) -> usize {
    let n = if src.len() < dst.len() { src.len() } else { dst.len() };
    let mut i = 0;
    while i < n { dst[i] = src[i]; i += 1; }
    n
}

/* UTF-8 → UTF-16LE，返回字节数；空间不足返回 None */
fn utf8_to_u16(src: &[u8], dst: &mut [u8]) -> Option<usize> {
    let mut i = 0usize;
    let mut o = 0usize;
    while i < src.len() {
        let b0 = src[i];
        let cp: u32;
        if b0 < 0x80 { cp = b0 as u32; i += 1; }
        else if (b0 & 0xE0) == 0xC0 && i + 1 < src.len() {
            cp = (((b0 & 0x1F) as u32) << 6) | ((src[i + 1] & 0x3F) as u32); i += 2;
        } else if (b0 & 0xF0) == 0xE0 && i + 2 < src.len() {
            cp = (((b0 & 0x0F) as u32) << 12) | (((src[i + 1] & 0x3F) as u32) << 6)
                | ((src[i + 2] & 0x3F) as u32); i += 3;
        } else if (b0 & 0xF8) == 0xF0 && i + 3 < src.len() {
            cp = (((b0 & 0x07) as u32) << 18) | (((src[i + 1] & 0x3F) as u32) << 12)
                | (((src[i + 2] & 0x3F) as u32) << 6) | ((src[i + 3] & 0x3F) as u32); i += 4;
        } else {
            cp = 0xFFFD; i += 1;
        }
        if cp >= 0x10000 {
            if o + 4 > dst.len() { return None; }
            let v = cp - 0x10000;
            let hi = 0xD800 + (v >> 10);
            let lo = 0xDC00 + (v & 0x3FF);
            dst[o] = hi as u8; dst[o + 1] = (hi >> 8) as u8;
            dst[o + 2] = lo as u8; dst[o + 3] = (lo >> 8) as u8;
            o += 4;
        } else {
            if o + 2 > dst.len() { return None; }
            dst[o] = cp as u8; dst[o + 1] = (cp >> 8) as u8;
            o += 2;
        }
    }
    Some(o)
}

/* UTF-16LE → UTF-8（NUL 结尾），返回写入字节数（不含结尾 NUL） */
fn u16_to_utf8(src: &[u8], dst: &mut [u8]) -> usize {
    let n = src.len() & !1usize;
    let mut i = 0usize;
    let mut o = 0usize;
    while i + 1 < n {
        let mut cp = (src[i] as u32) | ((src[i + 1] as u32) << 8);
        i += 2;
        if cp >= 0xD800 && cp <= 0xDBFF && i + 1 < n {
            let lo = (src[i] as u32) | ((src[i + 1] as u32) << 8);
            if lo >= 0xDC00 && lo <= 0xDFFF {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                i += 2;
            }
        }
        let need = if cp < 0x80 { 1 } else if cp < 0x800 { 2 } else if cp < 0x10000 { 3 } else { 4 };
        if o + need + 1 > dst.len() { break; }
        if need == 1 { dst[o] = cp as u8; o += 1; }
        else if need == 2 {
            dst[o] = (0xC0 | (cp >> 6)) as u8;
            dst[o + 1] = (0x80 | (cp & 0x3F)) as u8;
            o += 2;
        } else if need == 3 {
            dst[o] = (0xE0 | (cp >> 12)) as u8;
            dst[o + 1] = (0x80 | ((cp >> 6) & 0x3F)) as u8;
            dst[o + 2] = (0x80 | (cp & 0x3F)) as u8;
            o += 3;
        } else {
            dst[o] = (0xF0 | (cp >> 18)) as u8;
            dst[o + 1] = (0x80 | ((cp >> 12) & 0x3F)) as u8;
            dst[o + 2] = (0x80 | ((cp >> 6) & 0x3F)) as u8;
            dst[o + 3] = (0x80 | (cp & 0x3F)) as u8;
            o += 4;
        }
    }
    dst[o] = 0;
    o
}

/* 把外部路径规整为共享内相对路径（反斜杠分隔，无首尾斜杠，无 . / ..） */
fn norm_share_path(src: &[u8], dst: &mut [u8]) -> Option<usize> {
    let mut i = 0usize;
    let mut o = 0usize;
    while i < src.len() {
        while i < src.len() && (src[i] == b'/' || src[i] == b'\\') { i += 1; }
        let start = i;
        while i < src.len() && src[i] != b'/' && src[i] != b'\\' { i += 1; }
        let clen = i - start;
        if clen == 0 { continue; }
        if clen == 1 && src[start] == b'.' { continue; }
        if clen == 2 && src[start] == b'.' && src[start + 1] == b'.' { return None; }
        if o + clen + 1 > dst.len() { return None; }
        if o > 0 { dst[o] = b'\\'; o += 1; }
        let mut k = 0;
        while k < clen { dst[o] = src[start + k]; o += 1; k += 1; }
    }
    Some(o)
}

fn filetime_to_unix(ft: u64) -> u64 {
    const EPOCH: u64 = 11644473600u64;
    let secs = ft / 10000000u64;
    if secs > EPOCH { secs - EPOCH } else { 0 }
}

unsafe fn status_to_err(status: u32) -> i32 {
    if status == 0 { return 0; }
    match status {
        STATUS_ACCESS_DENIED => SMB_E_ACCESS,
        STATUS_LOGON_FAILURE => SMB_E_AUTH,
        STATUS_NO_SUCH_FILE | STATUS_OBJECT_NAME_NOT_FOUND | STATUS_OBJECT_PATH_NOT_FOUND => SMB_E_NOENT,
        STATUS_OBJECT_NAME_COLLISION => SMB_E_EXIST,
        STATUS_NOT_A_DIRECTORY => SMB_E_NOTDIR,
        STATUS_FILE_IS_A_DIRECTORY => SMB_E_ISDIR,
        STATUS_DISK_FULL => SMB_E_NOSPC,
        STATUS_DIRECTORY_NOT_EMPTY => SMB_E_NOTEMPTY,
        STATUS_BAD_NETWORK_NAME | STATUS_NETWORK_NAME_DELETED => SMB_E_SHARE,
        STATUS_SHARING_VIOLATION => SMB_E_SHARE_BUSY,
        STATUS_NOT_SUPPORTED | STATUS_INVALID_PARAMETER => SMB_E_UNSUPPORTED,
        STATUS_USER_SESSION_DELETED | STATUS_INVALID_HANDLE => SMB_E_PROTO,
        _ => SMB_E_IO,
    }
}

/* ------------------------------ 传输层回调 ------------------------------ */
#[no_mangle]
pub unsafe extern "C" fn smb_transport_set(tp: *const SmbTransport) {
    if tp.is_null() { return; }
    let dst = &mut *TP.0.get();
    *dst = SmbTransport {
        connect: (*tp).connect, send: (*tp).send, recv: (*tp).recv,
        close: (*tp).close, now_unix: (*tp).now_unix,
    };
}

unsafe fn tp_connect(server: *const c_char, port: c_int, timeout_ms: c_int) -> i32 {
    match (*TP.0.get()).connect {
        Some(f) => f(server, port, timeout_ms),
        None => -1,
    }
}
unsafe fn tp_send(data: *const u8, len: usize) -> bool {
    match (*TP.0.get()).send {
        Some(f) => f(data, len as c_int) == len as c_int,
        None => false,
    }
}
unsafe fn tp_recv(dst: *mut u8, want: usize, timeout_ms: c_int) -> c_int {
    match (*TP.0.get()).recv {
        Some(f) => f(dst, want as c_int, timeout_ms),
        None => -1,
    }
}
unsafe fn tp_close() {
    if let Some(f) = (*TP.0.get()).close { f(); }
}
unsafe fn now_unix() -> u64 {
    match (*TP.0.get()).now_unix {
        Some(f) => f(),
        None => 0,
    }
}

unsafe fn rand_fill(dst: *mut u8, n: usize) {
    let s = sess();
    if s.rng == 0 {
        s.rng = now_unix() ^ 0x9E3779B97F4A7C15u64 ^ 0x123456789ABCDEFu64;
        if s.rng == 0 { s.rng = 0xA5A5A5A5DEADBEEFu64; }
    }
    let mut i = 0;
    while i < n {
        let mut x = s.rng;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        s.rng = x;
        let v = x.wrapping_mul(0x2545F4914F6CDD1Du64);
        *dst.add(i) = (v >> 24) as u8;
        i += 1;
    }
}

/* ------------------------------ 帧收发 ------------------------------ */
unsafe fn rx_exact(dst: *mut u8, n: usize) -> bool {
    let mut got = 0usize;
    while got < n {
        let left = n - got;
        let want = if left > 2048 { 2048 } else { left };
        let r = tp_recv(dst.add(got), want, 5000);
        if r <= 0 { return false; }
        if r as usize > want { return false; }
        got += r as usize;
    }
    true
}

unsafe fn frame_send(len: usize) -> i32 {
    if len > RX_CAP { return 0; }
    let h = [0u8, (len >> 16) as u8, (len >> 8) as u8, len as u8];
    if !tp_send(h.as_ptr(), 4) { return 0; }
    if !tp_send(tx().as_ptr(), len) { return 0; }
    1
}

unsafe fn frame_recv() -> i32 {
    let mut h = [0u8; 4];
    if !rx_exact(h.as_mut_ptr(), 4) { return -SMB_E_TIMEOUT; }
    if h[0] != 0 { return -SMB_E_PROTO; }
    let len = ((h[1] as usize) << 16) | ((h[2] as usize) << 8) | (h[3] as usize);
    if len < 64 || len > RX_CAP { return -SMB_E_PROTO; }
    if !rx_exact(rx().as_mut_ptr(), len) { return -SMB_E_TIMEOUT; }
    len as i32
}

/* 计算 16 字节签名：把消息中签名字段视作全零 */
unsafe fn compute_sig(key: &[u8; 16], dialect: u16, msg: *const u8, len: usize) -> [u8; 16] {
    let sigp = msg.add(48) as *mut u8;
    let mut save = [0u8; 16];
    let mut i = 0;
    while i < 16 { save[i] = *sigp.add(i); *sigp.add(i) = 0; i += 1; }
    let mut out = [0u8; 16];
    if dialect >= DIALECT_300 {
        let tag = aes_cmac(key, core::slice::from_raw_parts(msg, len));
        i = 0;
        while i < 16 { out[i] = tag[i]; i += 1; }
    } else {
        let h = hmac_sha256(key, core::slice::from_raw_parts(msg, len));
        i = 0;
        while i < 16 { out[i] = h[i]; i += 1; }
    }
    i = 0;
    while i < 16 { *sigp.add(i) = save[i]; i += 1; }
    out
}

unsafe fn write_header(cmd: u16, sid: u64, tid: u32) {
    let b = tx();
    b[0] = 0xFE; b[1] = b'S'; b[2] = b'M'; b[3] = b'B';
    putu16(&mut b[4..6], 64);
    putu16(&mut b[6..8], 1);
    putu32(&mut b[8..12], 0);
    putu16(&mut b[12..14], cmd);
    putu16(&mut b[14..16], 8);
    putu32(&mut b[16..20], 0);
    putu32(&mut b[20..24], 0);
    putu64(&mut b[24..32], 0);
    putu32(&mut b[32..36], 0);
    putu32(&mut b[36..40], tid);
    putu64(&mut b[40..48], sid);
    let mut i = 48;
    while i < 64 { b[i] = 0; i += 1; }
}

/* 发送已写入 TX（header 0..64 + body 64..64+body_len）的请求并接收响应。
   返回 0 表示拿到了完整响应（NTSTATUS 在 sess.rx_status），负值为传输/协议/验签错误。 */
unsafe fn do_exchange(cmd: u16, body_len: usize, preauth: bool) -> i32 {
    if body_len + 64 > TX_CAP { return -SMB_E_PROTO; }
    let s = sess();
    let msg_len = 64 + body_len;
    {
        let b = tx();
        putu64(&mut b[24..32], s.msg_id);
        s.msg_id = s.msg_id.wrapping_add(1);
        putu16(&mut b[6..8], 1);
        putu16(&mut b[14..16], 8);
        let sign_it = s.signing_active && cmd != CMD_NEGOTIATE && cmd != CMD_SESSION_SETUP;
        if sign_it {
            let fl = rdu32(&b[16..20]) | FLAG_SIGNED;
            putu32(&mut b[16..20], fl);
            let sig = compute_sig(&s.signing_key, s.dialect, b.as_ptr(), msg_len);
            let mut i = 0;
            while i < 16 { b[48 + i] = sig[i]; i += 1; }
        }
        if preauth && s.preauth_track {
            preauth_update(s, &b[0..msg_len]);
        }
    }
    if frame_send(msg_len) == 0 { return -SMB_E_NET; }
    let mut tries = 0;
    loop {
        let flen = frame_recv();
        if flen < 0 { return flen; }
        let len = flen as usize;
        let r = rx();
        if r[0] != 0xFE || r[1] != b'S' || r[2] != b'M' || r[3] != b'B' { return -SMB_E_PROTO; }
        let status = rdu32(&r[8..12]);
        /* SMB 3.1.1：最终 SESSION_SETUP 成功响应不计入预认证哈希（签名密钥
           在发送该响应前即已由服务端按“含 Type3 请求”的哈希推导）。 */
        if preauth && s.preauth_track && !(cmd == CMD_SESSION_SETUP && status == STATUS_SUCCESS) {
            preauth_update(s, &r[0..len]);
        }
        if status == STATUS_PENDING {
            tries += 1;
            if tries > 4 { return -SMB_E_PROTO; }
            continue;
        }
        s.rx_len = len;
        s.rx_status = status;
        let flags = rdu32(&r[16..20]);
        if cmd != CMD_NEGOTIATE && cmd != CMD_SESSION_SETUP {
            if (flags & FLAG_SIGNED) != 0 {
                if s.signing_active {
                    let mut save = [0u8; 16];
                    let mut i = 0;
                    while i < 16 { save[i] = r[48 + i]; r[48 + i] = 0; i += 1; }
                    let exp = compute_sig(&s.signing_key, s.dialect, r.as_ptr(), len);
                    i = 0;
                    while i < 16 { r[48 + i] = save[i]; i += 1; }
                    i = 0;
                    while i < 16 {
                        if save[i] != exp[i] { return -SMB_E_PROTO; }
                        i += 1;
                    }
                }
            } else if s.signing_active && s.signing_required {
                return -SMB_E_PROTO;
            }
        }
        return 0;
    }
}

/* ------------------------------ 会话生命周期 ------------------------------ */
unsafe fn reset_state() {
    let s = sess();
    let rng = s.rng;
    *s = SmbSession::new();
    s.rng = rng;
}

#[no_mangle]
pub unsafe extern "C" fn smb_session_abort() -> c_int {
    tp_close();
    reset_state();
    0
}

unsafe fn preauth_update(s: &mut SmbSession, data: &[u8]) {
    /* 链式：H = SHA512(H || data)，H 初值为 64 个 0 字节 */
    let mut h = Sha512::new();
    h.update(&s.preauth);
    h.update(data);
    s.preauth = h.finish();
}

unsafe fn negotiate() -> i32 {
    let s = sess();
    s.preauth = [0u8; 64];
    s.preauth_track = true;
    write_header(CMD_NEGOTIATE, 0, 0);
    {
        let b = tx();
        let body = &mut b[64..];
        putu16(&mut body[0..2], 36);
        putu16(&mut body[2..4], 5);
        putu16(&mut body[4..6], SMB2_NEGOTIATE_SIGNING_ENABLED);
        putu16(&mut body[6..8], 0);
        putu32(&mut body[8..12], 0x00000004);   /* LARGE_MTU */
        rand_fill(body[12..28].as_mut_ptr(), 16);
        /* dialects at 36 */
        putu16(&mut body[36..38], DIALECT_202);
        putu16(&mut body[38..40], DIALECT_210);
        putu16(&mut body[40..42], DIALECT_300);
        putu16(&mut body[42..44], DIALECT_302);
        putu16(&mut body[44..46], DIALECT_311);
        putu16(&mut body[46..48], 0);
        /* 3.1.1 协商上下文：PREAUTH_INTEGRITY_CAPABILITIES，偏移 = 64 + 48 = 112 */
        putu32(&mut body[28..32], 112);
        putu16(&mut body[32..34], 1);
        putu16(&mut body[34..36], 0);
        /* context @ body[48]，SMB2_PREAUTH_INTEGRITY_CAPABILITIES：
           ContextType(2) DataLength(2) Reserved(4) HashAlgorithmCount(2)
           SaltLength(2) HashAlgorithms(2*n) Salt(SaltLength) */
        putu16(&mut body[48..50], 0x0001);
        putu16(&mut body[50..52], 38);
        putu32(&mut body[52..56], 0);
        putu16(&mut body[56..58], 1);      /* HashAlgorithmCount */
        putu16(&mut body[58..60], 32);     /* SaltLength */
        putu16(&mut body[60..62], 0x0001); /* SHA-512 */
        rand_fill(body[62..94].as_mut_ptr(), 32);
        /* 尾部 2 字节对齐填充（ctx 从 body[48] 起 46 字节 -> 94，补齐到 8 的倍数 96） */
        let mut z = 94;
        while z < 96 { body[z] = 0; z += 1; }
    }
    let r = do_exchange(CMD_NEGOTIATE, 96, true);
    if r < 0 { return r; }
    if s.rx_status != STATUS_SUCCESS {
        return status_to_err(s.rx_status);
    }
    if s.rx_len < 64 + 64 { return -SMB_E_PROTO; }
    let rbuf = rx();
    let body = 64usize;
    let dialect = rdu16(&rbuf[body + 4..body + 6]);
    if dialect != DIALECT_202 && dialect != DIALECT_210 && dialect != DIALECT_300
        && dialect != DIALECT_302 && dialect != DIALECT_311 {
        return -SMB_E_PROTO;
    }
    let secmode = rdu16(&rbuf[body + 2..body + 4]);
    let max_t = rdu32(&rbuf[body + 28..body + 32]);
    let max_r = rdu32(&rbuf[body + 32..body + 36]);
    let max_w = rdu32(&rbuf[body + 36..body + 40]);
    s.dialect = dialect;
    s.security_mode = secmode;
    s.signing_required = (secmode & SMB2_NEGOTIATE_SIGNING_REQUIRED) != 0;
    s.max_transact = if max_t > 0 && max_t < 65536 { max_t } else { 65536 };
    s.max_read = if max_r > 0 && max_r < 65536 { max_r } else { 65536 };
    s.max_write = if max_w > 0 && max_w < 65536 { max_w } else { 65536 };
    if dialect != DIALECT_311 { s.preauth_track = false; }
    0
}

/* 在安全缓冲里定位 NTLMSSP 令牌，返回 (起始, 长度) */
fn find_ntlmssp(buf: &[u8]) -> Option<(usize, usize)> {
    let sig = b"NTLMSSP\0";
    if buf.len() < 16 { return None; }
    let mut i = 0usize;
    while i + 8 <= buf.len() {
        let mut ok = true;
        let mut k = 0;
        while k < 8 {
            if buf[i + k] != sig[k] { ok = false; break; }
            k += 1;
        }
        if ok { return Some((i, buf.len() - i)); }
        i += 1;
    }
    None
}

/* 解析 Type2 Challenge，补齐消息长度等信息 */
struct Chal {
    flags: u32,
    challenge: [u8; 8],
    ti_off: usize,
    ti_len: usize,
    msg_len: usize,
}
fn parse_type2(tok: &[u8]) -> Option<Chal> {
    if tok.len() < 32 { return None; }
    if &tok[0..8] != b"NTLMSSP\0" { return None; }
    if rdu32(&tok[8..12]) != 2 { return None; }
    let flags = rdu32(&tok[20..24]);
    let mut chal = [0u8; 8];
    let mut i = 0;
    while i < 8 { chal[i] = tok[24 + i]; i += 1; }
    let mut ti_off = 0usize;
    let mut ti_len = 0usize;
    if tok.len() >= 48 {
        ti_len = rdu16(&tok[40..42]) as usize;
        ti_off = rdu32(&tok[44..48]) as usize;
    }
    let fixed = if (flags & 0x02000000) != 0 { 56usize } else { 48usize };
    let mut msg_len = fixed;
    if ti_len > 0 && ti_off >= 48 {
        if ti_off + ti_len > tok.len() { return None; }
        if ti_off + ti_len > msg_len { msg_len = ti_off + ti_len; }
    }
    /* target name 字段 */
    if tok.len() >= 16 {
        let tn_len = rdu16(&tok[12..14]) as usize;
        let tn_off = rdu32(&tok[16..20]) as usize;
        if tn_len > 0 && tn_off >= 48 && tn_off + tn_len <= tok.len() && tn_off + tn_len > msg_len {
            msg_len = tn_off + tn_len;
        }
    }
    if msg_len > tok.len() { msg_len = tok.len(); }
    Some(Chal { flags, challenge: chal, ti_off, ti_len, msg_len })
}

/* 构造 NTLMSSP Type1（返回长度） */
unsafe fn build_type1(out: &mut [u8]) -> usize {
    if out.len() < 40 { return 0; }
    let mut i = 0;
    while i < 40 { out[i] = 0; i += 1; }
    out[0] = b'N'; out[1] = b'T'; out[2] = b'L'; out[3] = b'M';
    out[4] = b'S'; out[5] = b'S'; out[6] = b'P'; out[7] = 0;
    putu32(&mut out[8..12], 1);
    putu32(&mut out[12..16], NTLM_FLAGS);
    putu16(&mut out[16..18], 0); putu16(&mut out[18..20], 0);
    putu32(&mut out[20..24], 40);
    putu16(&mut out[24..26], 0); putu16(&mut out[26..28], 0);
    putu32(&mut out[28..32], 40);
    /* Version: 10.0.19041, NTLMRev 15 */
    out[32] = 10; out[33] = 0;
    out[34] = 0x41; out[35] = 0x4A;
    out[36] = 0; out[37] = 0; out[38] = 0;
    out[39] = 15;
    40
}

/* 构造 Type3 Authenticate（返回长度）。失败返回 0。 */
unsafe fn build_type3(out: &mut [u8], t1: &[u8], t2: &[u8], chal: &Chal,
                      user_u16: &[u8], domain_u16: &[u8], pass_u16: &[u8]) -> usize {
    let mut ti_buf = [0u8; 768];
    let mut ti_len = 0usize;
    if chal.ti_len > 0 && chal.ti_off >= 48 && chal.ti_off + chal.ti_len <= t2.len() {
        ti_len = chal.ti_len;
        if ti_len > ti_buf.len() - 4 { return 0; }
        let mut k = 0;
        while k < ti_len { ti_buf[k] = t2[chal.ti_off + k]; k += 1; }
    }
    /* 确保 AV_PAIR 以 EOL 结尾 */
    let mut has_eol = false;
    {
        let mut off = 0usize;
        while off + 4 <= ti_len {
            let id = rdu16(&ti_buf[off..off + 2]);
            let vl = rdu16(&ti_buf[off + 2..off + 4]) as usize;
            if id == 0 { has_eol = true; break; }
            off += 4 + vl;
            if off > ti_len { break; }
        }
    }
    if !has_eol {
        if ti_len + 4 > ti_buf.len() { return 0; }
        ti_buf[ti_len] = 0; ti_buf[ti_len + 1] = 0; ti_buf[ti_len + 2] = 0; ti_buf[ti_len + 3] = 0;
        ti_len += 4;
    }
    if ti_len == 4 {
        /* 服务端没给 TargetInfo：拼一组最基本 AV_PAIR */
        let mut off = 0usize;
        /* NbDomainName(2) */
        let mut dv = [0u8; 64];
        let dn = utf8_to_u16(b"WORKGROUP", &mut dv).unwrap_or(0);
        ti_buf[off] = 2; ti_buf[off + 1] = 0;
        putu16(&mut ti_buf[off + 2..off + 4], dn as u16);
        let mut k = 0; while k < dn { ti_buf[off + 4 + k] = dv[k]; k += 1; }
        off += 4 + dn;
        /* NbComputerName(1) */
        let mut sv = [0u8; 64];
        let sn = utf8_to_u16(b"TESTSRV", &mut sv).unwrap_or(0);
        ti_buf[off] = 1; ti_buf[off + 1] = 0;
        putu16(&mut ti_buf[off + 2..off + 4], sn as u16);
        k = 0; while k < sn { ti_buf[off + 4 + k] = sv[k]; k += 1; }
        off += 4 + sn;
        /* EOL */
        ti_buf[off] = 0; ti_buf[off + 1] = 0; ti_buf[off + 2] = 0; ti_buf[off + 3] = 0;
        ti_len = off + 4;
    }
    /* 找服务端时间戳 AV_PAIR，没有就用当前时间；同时记录是否存在
       时间戳（决定 AUTHENTICATE_MESSAGE 是否携带 MIC） */
    let mut ts = [0u8; 8];
    let mut has_mic = false;
    {
        let mut found = false;
        let mut off = 0usize;
        while off + 4 <= ti_len {
            let id = rdu16(&ti_buf[off..off + 2]);
            let vl = rdu16(&ti_buf[off + 2..off + 4]) as usize;
            if id == 0 { break; }
            if id == 7 && vl == 8 && off + 12 <= ti_len {
                let mut k = 0;
                while k < 8 { ts[k] = ti_buf[off + 4 + k]; k += 1; }
                found = true;
                has_mic = true;
                break;
            }
            off += 4 + vl;
        }
        if !found {
            let unix = now_unix();
            let ft = if unix > 0 { (unix + 11644473600u64).wrapping_mul(10000000u64) } else { 133444736000000000u64 };
            putu64(&mut ts, ft);
        }
    }
    let mut client_chal = [0u8; 8];
    rand_fill(client_chal.as_mut_ptr(), 8);

    let ntowf = ntowfv2(user_u16, domain_u16, pass_u16);
    /* blob */
    let mut blob = [0u8; 1024];
    if 28 + ti_len > blob.len() { return 0; }
    blob[0] = 1; blob[1] = 1;
    let mut k = 0;
    while k < 8 { blob[8 + k] = ts[k]; blob[16 + k] = client_chal[k]; k += 1; }
    k = 0;
    while k < ti_len { blob[28 + k] = ti_buf[k]; k += 1; }
    let blob_len = 28 + ti_len;
    let (proof, skey) = ntlmv2_nt_response(&ntowf, &chal.challenge, &blob[0..blob_len]);
    let lm = ntlmv2_lm_response(&ntowf, &chal.challenge, &client_chal);

    let mut resp_flags = NTLM_FLAGS & chal.flags;
    resp_flags |= 0x00000001 | 0x00000200 | 0x00080000; /* UNICODE|NTLM|EXTENDED */
    resp_flags &= !(0x00000020 /*SEAL*/ | 0x40000000 /*KEY_EXCH*/ | 0x00000080 /*LM_KEY*/ | 0x00000040 /*DATAGRAM*/ | 0x00000800 /*ANONYMOUS*/);
    let with_ver = (resp_flags & 0x02000000) != 0;

    /* MS-NLMP 2.2.1.3 AUTHENTICATE_MESSAGE 头：
       Signature(8) Type(4) LmFields(8) NtFields(8) DomainFields(8)
       UserFields(8) WorkstationFields(8) EncSessionKey(8) Flags(4)
       [Version(8)] [MIC(16)] Payload */
    let mic_off = 64usize + if with_ver { 8 } else { 0 };
    let hdr_len = mic_off + if has_mic { 16 } else { 0 };
    let mut payload = [0u8; 1024];
    let mut plen = 0usize;
    /* domain */
    let dom_off = hdr_len + plen;
    let mut i = 0;
    while i < domain_u16.len() && plen + 1 < payload.len() { payload[plen] = domain_u16[i]; plen += 1; i += 1; }
    let dom_len = plen; /* 相对 hdr_len 的起止 */
    let user_off = hdr_len + plen;
    let ustart = plen;
    i = 0;
    while i < user_u16.len() && plen + 1 < payload.len() { payload[plen] = user_u16[i]; plen += 1; i += 1; }
    let user_len = plen - ustart;
    let host_off = hdr_len + plen;
    let hstart = plen;
    let mut host = [0u8; 32];
    let host_len = utf8_to_u16(b"LOONGOS", &mut host).unwrap_or(0);
    i = 0;
    while i < host_len && plen + 1 < payload.len() { payload[plen] = host[i]; plen += 1; i += 1; }
    let wlen = plen - hstart;
    let lm_off = hdr_len + plen;
    i = 0;
    while i < 24 && plen < payload.len() { payload[plen] = lm[i]; plen += 1; i += 1; }
    let nt_off = hdr_len + plen;
    i = 0;
    while i < 16 && plen < payload.len() { payload[plen] = proof[i]; plen += 1; i += 1; }
    i = 0;
    while i < blob_len && plen < payload.len() { payload[plen] = blob[i]; plen += 1; i += 1; }
    let nt_len = 16 + blob_len;
    if hdr_len + plen > out.len() { return 0; }
    let total = hdr_len + plen;
    if total > out.len() { return 0; }
    /* Header */
    let mut z = 0; while z < hdr_len { out[z] = 0; z += 1; }
    out[0] = b'N'; out[1] = b'T'; out[2] = b'L'; out[3] = b'M';
    out[4] = b'S'; out[5] = b'S'; out[6] = b'P'; out[7] = 0;
    putu32(&mut out[8..12], 3);
    /* LmChallengeResponseFields @ 12..20 */
    putu16(&mut out[12..14], 24); putu16(&mut out[14..16], 24);
    putu32(&mut out[16..20], lm_off as u32);
    /* NtChallengeResponseFields @ 20..28 */
    putu16(&mut out[20..22], nt_len as u16); putu16(&mut out[22..24], nt_len as u16);
    putu32(&mut out[24..28], nt_off as u32);
    /* DomainNameFields @ 28..36 */
    putu16(&mut out[28..30], dom_len as u16); putu16(&mut out[30..32], dom_len as u16);
    putu32(&mut out[32..36], dom_off as u32);
    /* UserNameFields @ 36..44 */
    putu16(&mut out[36..38], user_len as u16); putu16(&mut out[38..40], user_len as u16);
    putu32(&mut out[40..44], user_off as u32);
    /* WorkstationFields @ 44..52 */
    putu16(&mut out[44..46], wlen as u16); putu16(&mut out[46..48], wlen as u16);
    putu32(&mut out[48..52], host_off as u32);
    /* EncryptedRandomSessionKeyFields @ 52..60 */
    putu16(&mut out[52..54], 0); putu16(&mut out[54..56], 0);
    putu32(&mut out[56..60], 0);
    /* NegotiateFlags @ 60..64 */
    putu32(&mut out[60..64], resp_flags);
    if with_ver {
        out[64] = 10; out[65] = 0; out[66] = 0x41; out[67] = 0x4A;
        out[68] = 0; out[69] = 0; out[70] = 0; out[71] = 15;
    }
    i = 0;
    while i < plen { out[hdr_len + i] = payload[i]; i += 1; }
    if has_mic {
        /* MIC = HMAC_MD5(SessionBaseKey, Type1 || Type2 || Type3[MIC=0]) */
        let mut micbuf = [0u8; 2048];
        let mut n = 0usize;
        i = 0; while i < t1.len() && n < micbuf.len() { micbuf[n] = t1[i]; n += 1; i += 1; }
        i = 0; while i < chal.msg_len && i < t2.len() && n < micbuf.len() { micbuf[n] = t2[i]; n += 1; i += 1; }
        i = 0; while i < total && n < micbuf.len() { micbuf[n] = out[i]; n += 1; i += 1; }
        let mic = hmac_md5(&skey, &micbuf[0..n]);
        i = 0; while i < 16 { out[mic_off + i] = mic[i]; i += 1; }
    }
    total
}

/* 执行 SessionSetup 单轮，返回 0 表示传输成功（状态在 rx_status）。
   token 为 NTLMSSP 令牌（可为空）。响应 session id 与状态由调用方取。 */
unsafe fn session_setup_round(sid: u64, token: &[u8]) -> i32 {
    if token.len() + 24 + 64 > TX_CAP { return -SMB_E_PROTO; }
    write_header(CMD_SESSION_SETUP, sid, 0);
    {
        let b = tx();
        let body = &mut b[64..];
        putu16(&mut body[0..2], 25);
        body[2] = 0;
        body[3] = (SMB2_NEGOTIATE_SIGNING_ENABLED & 0xff) as u8;
        putu32(&mut body[4..8], 0);
        putu32(&mut body[8..12], 0);
        putu16(&mut body[12..14], 88);
        putu16(&mut body[14..16], token.len() as u16);
        putu64(&mut body[16..24], 0);
        let mut i = 0;
        while i < token.len() { body[24 + i] = token[i]; i += 1; }
    }
    do_exchange(CMD_SESSION_SETUP, 24 + token.len(), sess().dialect == DIALECT_311 || sess().preauth_track)
}

unsafe fn session_authenticate(user: &[u8], pass: &[u8], domain: &[u8]) -> i32 {
    let s = sess();
    let mut user_u16 = [0u8; 256];
    let mut domain_u16 = [0u8; 256];
    let mut pass_u16 = [0u8; 256];
    let ul = match utf8_to_u16(user, &mut user_u16) { Some(v) => v, None => return -SMB_E_INVAL };
    let dl = match utf8_to_u16(domain, &mut domain_u16) { Some(v) => v, None => return -SMB_E_INVAL };
    let pl = match utf8_to_u16(pass, &mut pass_u16) { Some(v) => v, None => return -SMB_E_INVAL };

    /* 匿名 / 访客：空用户名与口令仍走标准 NTLMSSP Type1/2/3 流程
       （与主流客户端一致；直接发空安全缓冲会被 Samba 判为 INVALID_PARAMETER） */

    let mut t1 = [0u8; 64];
    let t1_len = build_type1(&mut t1);
    if t1_len == 0 { return -SMB_E_PROTO; }
    let r = session_setup_round(0, &t1[0..t1_len]);
    if r < 0 { return r; }
    if s.rx_status != STATUS_MORE_PROCESSING_REQUIRED {
        if s.rx_status == STATUS_SUCCESS {
            s.session_id = rdu64(&rx()[40..48]);
            s.guest = true;
            s.session_open = true;
            return 0;
        }
        return status_to_err(s.rx_status);
    }
    let sid = rdu64(&rx()[40..48]);
    s.session_id = sid;
    if s.rx_len < 64 + 8 { return -SMB_E_PROTO; }
    let rbuf = rx();
    let sec_off = rdu16(&rbuf[64 + 4..64 + 6]) as usize;
    let sec_len = rdu16(&rbuf[64 + 6..64 + 8]) as usize;
    if sec_off < 64 || sec_len == 0 || sec_off + sec_len > s.rx_len { return -SMB_E_PROTO; }
    let token = &rbuf[sec_off..sec_off + sec_len];
    let (noff, _nlen) = match find_ntlmssp(token) { Some(v) => v, None => return -SMB_E_PROTO };
    let tok = &token[noff..];
    let chal = match parse_type2(tok) { Some(c) => c, None => return -SMB_E_PROTO };
    let mut t2_copy = [0u8; 1024];
    if chal.msg_len > t2_copy.len() { return -SMB_E_PROTO; }
    let mut i = 0;
    while i < chal.msg_len { t2_copy[i] = tok[i]; i += 1; }

    let mut t3 = [0u8; 2048];
    let t3_len = build_type3(&mut t3, &t1[0..t1_len], &t2_copy[0..chal.msg_len], &chal,
                             &user_u16[0..ul], &domain_u16[0..dl], &pass_u16[0..pl]);
    if t3_len == 0 { return -SMB_E_PROTO; }
    let r = session_setup_round(sid, &t3[0..t3_len]);
    if r < 0 { return r; }
    if s.rx_status != STATUS_SUCCESS {
        return status_to_err(s.rx_status);
    }
    let new_sid = rdu64(&rx()[40..48]);
    if new_sid != 0 { s.session_id = new_sid; }
    let sf = rdu16(&rx()[64 + 2..64 + 4]);
    s.session_open = true;
    if (sf & SMB2_SESSION_FLAG_ENCRYPT_DATA) != 0 { s.encrypt_required = true; return -SMB_E_UNSUPPORTED; }
    s.guest = (sf & (SMB2_SESSION_FLAG_IS_GUEST | SMB2_SESSION_FLAG_IS_NULL)) != 0;
    /* 从 blob 重新推导会话基密钥：计算与 build_type3 中一致 */
    let ntowf = ntowfv2(&user_u16[0..ul], &domain_u16[0..dl], &pass_u16[0..pl]);
    let mut t3_nt_off = 0usize;
    let mut t3_nt_len = 0usize;
    if t3_len >= 64 {
        let nl = rdu16(&t3[20..22]) as usize;
        let no = rdu32(&t3[24..28]) as usize;
        if no + nl <= t3_len { t3_nt_off = no; t3_nt_len = nl; }
    }
    if t3_nt_off == 0 || t3_nt_len < 16 { return -SMB_E_PROTO; }
    let mut proof = [0u8; 16];
    i = 0; while i < 16 { proof[i] = t3[t3_nt_off + i]; i += 1; }
    let sk = hmac_md5(&ntowf, &proof);
    s.session_key = sk;
    if s.guest {
        s.signing_active = false;
        s.signing_key = [0; 16];
        if s.signing_required { return -SMB_E_AUTH; }
        return 0;
    }
    if s.dialect == DIALECT_311 {
        let ctx = s.preauth;
        let skey = s.session_key;
        kdf_sha256(&skey, b"SMBSigningKey\0", &ctx, &mut s.signing_key);
    } else if s.dialect >= DIALECT_300 {
        kdf_sha256(&s.session_key, b"SMB2AESCMAC\0", b"SmbSign\0", &mut s.signing_key);
    } else {
        s.signing_key = s.session_key;
    }
    s.signing_active = (s.security_mode & SMB2_NEGOTIATE_SIGNING_ENABLED) != 0;
    if s.signing_required { s.signing_active = true; }
    0
}

#[no_mangle]
pub unsafe extern "C" fn smb_session_open(server: *const c_char, user: *const c_char,
                                          pass: *const c_char, domain: *const c_char,
                                          port: c_int, timeout_ms: c_int) -> c_int {
    if server.is_null() { return -SMB_E_INVAL; }
    tp_close();
    reset_state();
    let s = sess();
    let srv = cstr_slice(server);
    if srv.is_empty() || srv.len() >= 127 { return -SMB_E_INVAL; }
    copy_into(&mut s.server, srv);
    let p = if port <= 0 { 445 } else { port };
    if tp_connect(server, p, timeout_ms) != 0 {
        reset_state();
        return -SMB_E_NET;
    }
    s.connected = true;
    let r = negotiate();
    if r < 0 { tp_close(); reset_state(); return r; }
    let us = cstr_slice(user);
    let ps = cstr_slice(pass);
    let ds = cstr_slice(domain);
    let mut ub = [0u8; 128];
    let mut pb = [0u8; 128];
    let mut db = [0u8; 128];
    let ul = copy_into(&mut ub, us);
    let pl = copy_into(&mut pb, ps);
    let dl = copy_into(&mut db, ds);
    let r = session_authenticate(&ub[0..ul], &pb[0..pl], &db[0..dl]);
    if r < 0 { tp_close(); reset_state(); return r; }
    0
}

#[no_mangle]
pub unsafe extern "C" fn smb_tree_connect(share: *const c_char) -> c_int {
    let s = sess();
    if !s.session_open { return -SMB_E_INVAL; }
    let sh = cstr_slice(share);
    if sh.is_empty() || sh.len() >= 63 { return -SMB_E_INVAL; }
    /* 路径 \\server\share */
    let mut path = [0u8; 256];
    let mut plen = 0usize;
    path[plen] = b'\\'; plen += 1;
    path[plen] = b'\\'; plen += 1;
    let slen = cstr_len_b(&s.server);
    let mut i = 0;
    while i < slen && plen < 100 { path[plen] = s.server[i]; plen += 1; i += 1; }
    path[plen] = b'\\'; plen += 1;
    i = 0;
    while i < sh.len() && plen < 140 { path[plen] = sh[i]; plen += 1; i += 1; }
    let mut u16buf = [0u8; MAX_U16];
    let ulen = match utf8_to_u16(&path[0..plen], &mut u16buf) { Some(v) => v, None => return -SMB_E_INVAL };
    if ulen + 8 + 64 > TX_CAP { return -SMB_E_INVAL; }
    write_header(CMD_TREE_CONNECT, s.session_id, 0);
    {
        let b = tx();
        let body = &mut b[64..];
        putu16(&mut body[0..2], 9);
        putu16(&mut body[2..4], 0);
        putu16(&mut body[4..6], 72);
        putu16(&mut body[6..8], ulen as u16);
        let mut k = 0;
        while k < ulen { body[8 + k] = u16buf[k]; k += 1; }
    }
    let r = do_exchange(CMD_TREE_CONNECT, 8 + ulen, false);
    if r < 0 { return r; }
    if s.rx_status != STATUS_SUCCESS {
        return status_to_err(s.rx_status);
    }
    if s.rx_len < 64 + 16 { return -SMB_E_PROTO; }
    let rbuf = rx();
    let stype = rbuf[64 + 2];
    let sflags = rdu32(&rbuf[64 + 4..64 + 8]);
    let scap = rdu32(&rbuf[64 + 8..64 + 12]);
    s.tree_id = rdu32(&rbuf[36..40]);
    s.share_type = stype;
    s.share_flags = sflags;
    s.tree_cap = scap;
    copy_into(&mut s.share, sh);
    s.tree_open = true;
    if (sflags & SMB2_SHAREFLAG_ENCRYPT_DATA) != 0 {
        s.encrypt_required = true;
        return -SMB_E_UNSUPPORTED;   /* 加密共享暂不支持，避免明文误传 */
    }
    0
}

fn cstr_len_b(buf: &[u8]) -> usize {
    let mut n = 0;
    while n < buf.len() && buf[n] != 0 { n += 1; }
    n
}

#[no_mangle]
pub unsafe extern "C" fn smb_tree_disconnect() -> c_int {
    let s = sess();
    if !s.tree_open { return 0; }
    write_header(CMD_TREE_DISCONNECT, s.session_id, s.tree_id);
    {
        let b = tx();
        let body = &mut b[64..];
        putu16(&mut body[0..2], 4);
        putu16(&mut body[2..4], 0);
    }
    let r = do_exchange(CMD_TREE_DISCONNECT, 4, false);
    s.tree_open = false;
    s.tree_id = 0;
    if r < 0 { return r; }
    if s.rx_status != STATUS_SUCCESS { return status_to_err(s.rx_status); }
    0
}

#[no_mangle]
pub unsafe extern "C" fn smb_session_logoff() -> c_int {
    let s = sess();
    if s.session_open {
        write_header(CMD_LOGOFF, s.session_id, 0);
        {
            let b = tx();
            let body = &mut b[64..];
            putu16(&mut body[0..2], 4);
            putu16(&mut body[2..4], 0);
        }
        let _ = do_exchange(CMD_LOGOFF, 4, false);
    }
    tp_close();
    reset_state();
    0
}

#[no_mangle]
pub unsafe extern "C" fn smb_echo() -> c_int {
    let s = sess();
    if !s.session_open { return -SMB_E_INVAL; }
    write_header(CMD_ECHO, s.session_id, 0);
    {
        let b = tx();
        let body = &mut b[64..];
        putu16(&mut body[0..2], 4);
        putu16(&mut body[2..4], 0);
    }
    let r = do_exchange(CMD_ECHO, 4, false);
    if r < 0 { return r; }
    status_to_err(s.rx_status)
}

/* ------------------------------ 路径 / CREATE ------------------------------ */
unsafe fn path_to_u16(path: *const c_char, out: &mut [u8]) -> Option<usize> {
    let raw = cstr_slice(path);
    let mut norm = [0u8; MAX_PATH];
    let n = norm_share_path(raw, &mut norm)?;
    utf8_to_u16(&norm[0..n], out)
}

#[derive(Clone, Copy)]
struct CreateResp {
    fid: [u8; 16],
    size: u64,
    alloc: u64,
    attrs: u32,
    action: u32,
    mtime: u64,
    ctime: u64,
}
const CREATE_ZERO: CreateResp = CreateResp {
    fid: [0; 16], size: 0, alloc: 0, attrs: 0, action: 0, mtime: 0, ctime: 0,
};

unsafe fn raw_create(name_u16: &[u8], desired: u32, attrs: u32, disp: u32, options: u32,
                     out: *mut CreateResp) -> i32 {
    let s = sess();
    if !s.tree_open { return -SMB_E_INVAL; }
    if name_u16.len() + 57 + 64 > TX_CAP { return -SMB_E_INVAL; }
    let dyn_len = if name_u16.is_empty() { 1 } else { name_u16.len() };
    write_header(CMD_CREATE, s.session_id, s.tree_id);
    {
        let b = tx();
        let body = &mut b[64..];
        let mut i = 0;
        while i < 56 { body[i] = 0; i += 1; }
        putu16(&mut body[0..2], 57);
        body[2] = 0;                       /* SecurityFlags */
        body[3] = 0;                       /* RequestedOplockLevel = none */
        putu32(&mut body[4..8], 2);        /* ImpersonationLevel */
        putu64(&mut body[8..16], 0);       /* SmbCreateFlags */
        putu64(&mut body[16..24], 0);      /* Reserved */
        putu32(&mut body[24..28], desired);
        putu32(&mut body[28..32], attrs);
        putu32(&mut body[32..36], 7);      /* share read|write|delete */
        putu32(&mut body[36..40], disp);
        putu32(&mut body[40..44], options);
        putu16(&mut body[44..46], 120);
        putu16(&mut body[46..48], name_u16.len() as u16);
        putu32(&mut body[48..52], 0);
        putu32(&mut body[52..56], 0);
        let mut k = 0;
        while k < name_u16.len() { body[56 + k] = name_u16[k]; k += 1; }
        /* 动态区至少 1 字节（MS-SMB2 StructureSize=57：空名称也需 1 字节 Buffer） */
        if dyn_len < 1 { body[56] = 0; }
    }
    let r = do_exchange(CMD_CREATE, 56 + dyn_len, false);
    if r < 0 { return r; }
    if s.rx_status != STATUS_SUCCESS { return status_to_err(s.rx_status); }
    if s.rx_len < 64 + 88 { return -SMB_E_PROTO; }
    let rbuf = rx();
    let body = 64usize;
    if !out.is_null() {
        let o = &mut *out;
        *o = CREATE_ZERO;
        let mut i = 0;
        while i < 16 { o.fid[i] = rbuf[body + 64 + i]; i += 1; }
        o.action = rdu32(&rbuf[body + 4..body + 8]);
        o.ctime = rdu64(&rbuf[body + 8..body + 16]);
        o.mtime = rdu64(&rbuf[body + 24..body + 32]);
        o.alloc = rdu64(&rbuf[body + 40..body + 48]);
        o.size = rdu64(&rbuf[body + 48..body + 56]);
        o.attrs = rdu32(&rbuf[body + 56..body + 60]);
    }
    0
}

unsafe fn raw_close(fid: &[u8; 16], out_size: *mut u64) -> i32 {
    let s = sess();
    if !s.tree_open { return -SMB_E_INVAL; }
    write_header(CMD_CLOSE, s.session_id, s.tree_id);
    {
        let b = tx();
        let body = &mut b[64..];
        putu16(&mut body[0..2], 24);
        putu16(&mut body[2..4], 0);
        putu32(&mut body[4..8], 0);
        let mut i = 0;
        while i < 16 { body[8 + i] = fid[i]; i += 1; }
    }
    let r = do_exchange(CMD_CLOSE, 24, false);
    if r < 0 { return r; }
    if s.rx_status != STATUS_SUCCESS { return status_to_err(s.rx_status); }
    if !out_size.is_null() && s.rx_len >= 64 + 60 {
        *out_size = rdu64(&rx()[64 + 48..64 + 56]);
    }
    0
}

/* ------------------------------ 文件句柄 API ------------------------------ */
unsafe fn handle_store(fid: &[u8; 16]) -> c_int {
    let s = sess();
    let mut i = 0;
    while i < MAX_HANDLES {
        if !s.handles[i].used {
            s.handles[i].used = true;
            s.handles[i].fid = *fid;
            return i as c_int;
        }
        i += 1;
    }
    -SMB_E_TOO_MANY
}
unsafe fn handle_fid(h: c_int, fid: &mut [u8; 16]) -> bool {
    let s = sess();
    if h < 0 || h as usize >= MAX_HANDLES { return false; }
    let hi = h as usize;
    if !s.handles[hi].used { return false; }
    *fid = s.handles[hi].fid;
    true
}

#[no_mangle]
pub unsafe extern "C" fn smb_file_open(path: *const c_char, flags: c_int) -> c_int {
    let s = sess();
    if !s.tree_open { return -SMB_E_INVAL; }
    let mut name = [0u8; MAX_U16];
    let nlen = match path_to_u16(path, &mut name) { Some(v) => v, None => return -SMB_E_INVAL };
    let write = (flags & 2) != 0;
    let create = (flags & 4) != 0;
    let trunc = (flags & 8) != 0;
    let desired: u32;
    let disp: u32;
    let mut attrs = 0u32;
    let options = OPT_NON_DIRECTORY;
    if write {
        desired = ACC_WRITE;
        attrs = ATTR_NORMAL;
        if trunc { disp = DISP_OVERWRITE_IF; }
        else if create { disp = DISP_OPEN_IF; }
        else { disp = DISP_OPEN; }
    } else {
        desired = ACC_READ;
        disp = DISP_OPEN;
    }
    let mut cr = CREATE_ZERO;
    let r = raw_create(&name[0..nlen], desired, attrs, disp, options, &mut cr);
    if r < 0 { return r; }
    handle_store(&cr.fid)
}

#[no_mangle]
pub unsafe extern "C" fn smb_file_read(h: c_int, offset: u64, buf: *mut u8, cap: c_int) -> c_int {
    let s = sess();
    if buf.is_null() || cap <= 0 { return 0; }
    let mut fid = [0u8; 16];
    if !handle_fid(h, &mut fid) { return -SMB_E_INVAL; }
    let mut want = cap as usize;
    if want > READ_CHUNK { want = READ_CHUNK; }
    if (want as u32) > s.max_read && s.max_read > 0 { want = s.max_read as usize; }
    write_header(CMD_READ, s.session_id, s.tree_id);
    {
        let b = tx();
        let body = &mut b[64..];
        let mut i = 0;
        while i < 49 { body[i] = 0; i += 1; }
        putu16(&mut body[0..2], 49);
        putu32(&mut body[4..8], want as u32);
        putu64(&mut body[8..16], offset);
        i = 0;
        while i < 16 { body[16 + i] = fid[i]; i += 1; }
    }
    let r = do_exchange(CMD_READ, 49, false);
    if r < 0 { return r; }
    if s.rx_status == STATUS_END_OF_FILE { return 0; }
    if s.rx_status != STATUS_SUCCESS { return status_to_err(s.rx_status); }
    if s.rx_len < 64 + 16 { return -SMB_E_PROTO; }
    let rbuf = rx();
    let doff = rbuf[64 + 2] as usize;
    let dlen = rdu32(&rbuf[64 + 4..64 + 8]) as usize;
    if doff < 64 || doff + dlen > s.rx_len { return -SMB_E_PROTO; }
    if dlen > want { return -SMB_E_PROTO; }
    let mut i = 0;
    while i < dlen { *buf.add(i) = rbuf[doff + i]; i += 1; }
    dlen as c_int
}

#[no_mangle]
pub unsafe extern "C" fn smb_file_write(h: c_int, offset: u64, buf: *const u8, len: c_int) -> c_int {
    let s = sess();
    if len <= 0 || buf.is_null() { return 0; }
    let mut fid = [0u8; 16];
    if !handle_fid(h, &mut fid) { return -SMB_E_INVAL; }
    let mut chunk = len as usize;
    if chunk > WRITE_CHUNK { chunk = WRITE_CHUNK; }
    if (chunk as u32) > s.max_write && s.max_write > 0 { chunk = s.max_write as usize; }
    if chunk + 48 + 64 > TX_CAP { return -SMB_E_INVAL; }
    write_header(CMD_WRITE, s.session_id, s.tree_id);
    {
        let b = tx();
        let body = &mut b[64..];
        let mut i = 0;
        while i < 48 { body[i] = 0; i += 1; }
        putu16(&mut body[0..2], 49);
        putu16(&mut body[2..4], 112);
        putu32(&mut body[4..8], chunk as u32);
        putu64(&mut body[8..16], offset);
        i = 0;
        while i < 16 { body[16 + i] = fid[i]; i += 1; }
        i = 0;
        while i < chunk { body[48 + i] = *buf.add(i); i += 1; }
    }
    let r = do_exchange(CMD_WRITE, 48 + chunk, false);
    if r < 0 { return r; }
    if s.rx_status != STATUS_SUCCESS { return status_to_err(s.rx_status); }
    if s.rx_len < 64 + 16 { return -SMB_E_PROTO; }
    let cnt = rdu32(&rx()[64 + 4..64 + 8]) as i32;
    cnt
}

#[no_mangle]
pub unsafe extern "C" fn smb_file_flush(h: c_int) -> c_int {
    let s = sess();
    let mut fid = [0u8; 16];
    if !handle_fid(h, &mut fid) { return -SMB_E_INVAL; }
    write_header(CMD_FLUSH, s.session_id, s.tree_id);
    {
        let b = tx();
        let body = &mut b[64..];
        putu16(&mut body[0..2], 24);
        putu16(&mut body[2..4], 0);
        putu32(&mut body[4..8], 0);
        let mut i = 0;
        while i < 16 { body[8 + i] = fid[i]; i += 1; }
    }
    let r = do_exchange(CMD_FLUSH, 24, false);
    if r < 0 { return r; }
    status_to_err(s.rx_status)
}

#[no_mangle]
pub unsafe extern "C" fn smb_file_close(h: c_int) -> c_int {
    let s = sess();
    let mut fid = [0u8; 16];
    if !handle_fid(h, &mut fid) { return -SMB_E_INVAL; }
    let r = raw_close(&fid, core::ptr::null_mut());
    s.handles[h as usize].used = false;
    r
}

/* ------------------------------ 元数据 / 管理操作 ------------------------------ */
#[no_mangle]
pub unsafe extern "C" fn smb_stat_path(path: *const c_char, out: *mut SmbStat) -> c_int {
    if out.is_null() { return -SMB_E_INVAL; }
    let s = sess();
    if !s.tree_open { return -SMB_E_INVAL; }
    let mut name = [0u8; MAX_U16];
    let nlen = match path_to_u16(path, &mut name) { Some(v) => v, None => return -SMB_E_INVAL };
    let mut cr = CREATE_ZERO;
    let r = raw_create(&name[0..nlen], ACC_READ, 0, DISP_OPEN, 0, &mut cr);
    if r < 0 { return r; }
    let _ = raw_close(&cr.fid, core::ptr::null_mut());
    let o = &mut *out;
    o.is_dir = if (cr.attrs & ATTR_DIRECTORY) != 0 { 1 } else { 0 };
    o.size = cr.size;
    o.alloc = cr.alloc;
    o.attrs = cr.attrs;
    o.mtime = filetime_to_unix(cr.mtime);
    o.ctime = filetime_to_unix(cr.ctime);
    0
}

unsafe fn raw_set_info(fid: &[u8; 16], info_type: u8, info_class: u8, data: &[u8]) -> i32 {
    let s = sess();
    if !s.tree_open { return -SMB_E_INVAL; }
    if data.len() + 32 + 64 > TX_CAP { return -SMB_E_INVAL; }
    write_header(CMD_SET_INFO, s.session_id, s.tree_id);
    {
        let b = tx();
        let body = &mut b[64..];
        let mut i = 0;
        while i < 32 { body[i] = 0; i += 1; }
        putu16(&mut body[0..2], 33);
        body[2] = info_type;
        body[3] = info_class;
        putu32(&mut body[4..8], data.len() as u32);
        putu16(&mut body[8..10], 96);
        putu16(&mut body[10..12], 0);
        putu32(&mut body[12..16], 0);
        i = 0;
        while i < 16 { body[16 + i] = fid[i]; i += 1; }
        i = 0;
        while i < data.len() { body[32 + i] = data[i]; i += 1; }
    }
    let r = do_exchange(CMD_SET_INFO, 32 + data.len(), false);
    if r < 0 { return r; }
    status_to_err(s.rx_status)
}

unsafe fn delete_path(path: *const c_char, want_dir: c_int) -> c_int {
    let s = sess();
    if !s.tree_open { return -SMB_E_INVAL; }
    let mut name = [0u8; MAX_U16];
    let nlen = match path_to_u16(path, &mut name) { Some(v) => v, None => return -SMB_E_INVAL };
    let mut cr = CREATE_ZERO;
    let mut opts = 0u32;
    if want_dir > 0 { opts = OPT_DIRECTORY; }
    else if want_dir < 0 { opts = OPT_NON_DIRECTORY; }
    let r = raw_create(&name[0..nlen], ACC_DELETE, 0, DISP_OPEN, opts, &mut cr);
    if r < 0 { return r; }
    let mut buf = [0u8; 1];
    buf[0] = 1;
    let r = raw_set_info(&cr.fid, 1, 0x0D, &buf);
    let _ = raw_close(&cr.fid, core::ptr::null_mut());
    r
}

#[no_mangle]
pub unsafe extern "C" fn smb_file_delete(path: *const c_char) -> c_int {
    delete_path(path, 0)
}

#[no_mangle]
pub unsafe extern "C" fn smb_dir_mkdir(path: *const c_char) -> c_int {
    let s = sess();
    if !s.tree_open { return -SMB_E_INVAL; }
    let mut name = [0u8; MAX_U16];
    let nlen = match path_to_u16(path, &mut name) { Some(v) => v, None => return -SMB_E_INVAL };
    let mut cr = CREATE_ZERO;
    let r = raw_create(&name[0..nlen], ACC_WRITE, ATTR_DIRECTORY, DISP_CREATE, OPT_DIRECTORY, &mut cr);
    if r < 0 { return r; }
    let _ = raw_close(&cr.fid, core::ptr::null_mut());
    0
}

#[no_mangle]
pub unsafe extern "C" fn smb_dir_rmdir(path: *const c_char) -> c_int {
    delete_path(path, 1)
}

#[no_mangle]
pub unsafe extern "C" fn smb_file_rename(old: *const c_char, new: *const c_char) -> c_int {
    let s = sess();
    if !s.tree_open { return -SMB_E_INVAL; }
    let mut oname = [0u8; MAX_U16];
    let on = match path_to_u16(old, &mut oname) { Some(v) => v, None => return -SMB_E_INVAL };
    let mut nbuf = [0u8; MAX_U16];
    let nn = match path_to_u16(new, &mut nbuf) { Some(v) => v, None => return -SMB_E_INVAL };
    let mut cr = CREATE_ZERO;
    let r = raw_create(&oname[0..on], ACC_RENAME, 0, DISP_OPEN, 0, &mut cr);
    if r < 0 { return r; }
    let mut data = [0u8; 20 + MAX_U16];
    if 20 + nn > data.len() { let _ = raw_close(&cr.fid, core::ptr::null_mut()); return -SMB_E_INVAL; }
    data[0] = 1;                       /* ReplaceIfExists */
    putu64(&mut data[8..16], 0);       /* RootDirectory */
    putu32(&mut data[16..20], nn as u32);
    let mut i = 0;
    while i < nn { data[20 + i] = nbuf[i]; i += 1; }
    let r = raw_set_info(&cr.fid, 1, 0x0A, &data[0..20 + nn]);
    let _ = raw_close(&cr.fid, core::ptr::null_mut());
    r
}

#[no_mangle]
pub unsafe extern "C" fn smb_fs_space(path: *const c_char, total: *mut u64, avail: *mut u64) -> c_int {
    let s = sess();
    if !s.tree_open { return -SMB_E_INVAL; }
    let mut name = [0u8; MAX_U16];
    let nlen = match path_to_u16(path, &mut name) { Some(v) => v, None => return -SMB_E_INVAL };
    let mut cr = CREATE_ZERO;
    let r = raw_create(&name[0..nlen], ACC_READ, 0, DISP_OPEN, 0, &mut cr);
    if r < 0 { return r; }
    write_header(CMD_QUERY_INFO, s.session_id, s.tree_id);
    {
        let b = tx();
        let body = &mut b[64..];
        let mut i = 0;
        while i < 41 { body[i] = 0; i += 1; }
        putu16(&mut body[0..2], 41);
        body[2] = 2;          /* SMB2_0_INFO_FILESYSTEM */
        body[3] = 7;          /* FileFsFullSizeInformation */
        putu32(&mut body[4..8], 32);
        putu16(&mut body[8..10], 0);
        putu32(&mut body[12..16], 0);
        putu32(&mut body[16..20], 0);
        i = 0;
        while i < 16 { body[24 + i] = cr.fid[i]; i += 1; }
    }
    let r = do_exchange(CMD_QUERY_INFO, 41, false);
    let mut ret = 0;
    if r < 0 { ret = r; }
    else if s.rx_status != STATUS_SUCCESS { ret = status_to_err(s.rx_status); }
    else if s.rx_len < 64 + 8 { ret = -SMB_E_PROTO; }
    else {
        let rbuf = rx();
        let off = rdu16(&rbuf[64 + 2..64 + 4]) as usize;
        let len = rdu32(&rbuf[64 + 4..64 + 8]) as usize;
        if off < 64 || off + len > s.rx_len || len < 32 { ret = -SMB_E_PROTO; }
        else {
            /* FILE_FS_FULL_SIZE_INFORMATION:
               TotalAllocationUnits(8) CallerAvailable(8) ActualAvailable(8)
               SectorsPerAllocationUnit(4) BytesPerSector(4) */
            let total_units = rdu64(&rbuf[off..off + 8]);
            let avail_units = rdu64(&rbuf[off + 8..off + 16]);
            let spau = rdu32(&rbuf[off + 24..off + 28]) as u64;
            let bps = rdu32(&rbuf[off + 28..off + 32]) as u64;
            let unit = bps.saturating_mul(spau);
            if !total.is_null() { *total = total_units.saturating_mul(unit); }
            if !avail.is_null() { *avail = avail_units.saturating_mul(unit); }
        }
    }
    let _ = raw_close(&cr.fid, core::ptr::null_mut());
    ret
}

/* ------------------------------ 目录枚举 ------------------------------ */
#[no_mangle]
pub unsafe extern "C" fn smb_list_dir(path: *const c_char, cb: SmbDirCb, arg: *mut c_void) -> c_int {
    let s = sess();
    if !s.tree_open { return -SMB_E_INVAL; }
    let mut name = [0u8; MAX_U16];
    let nlen = match path_to_u16(path, &mut name) { Some(v) => v, None => return -SMB_E_INVAL };
    let mut cr = CREATE_ZERO;
    let r = raw_create(&name[0..nlen], ACC_LIST, 0, DISP_OPEN, OPT_DIRECTORY, &mut cr);
    if r < 0 { return r; }
    let mut count: c_int = 0;
    let mut loops = 0;
    loop {
        loops += 1;
        if loops > 10000 { let _ = raw_close(&cr.fid, core::ptr::null_mut()); return -SMB_E_PROTO; }
        write_header(CMD_QUERY_DIRECTORY, s.session_id, s.tree_id);
        {
            let b = tx();
            let body = &mut b[64..];
            let mut i = 0;
            while i < 32 { body[i] = 0; i += 1; }
            putu16(&mut body[0..2], 33);
            body[2] = 0x25;                 /* FileIdBothDirectoryInformation */
            body[3] = 0;
            putu32(&mut body[4..8], 0);
            i = 0;
            while i < 16 { body[8 + i] = cr.fid[i]; i += 1; }
            putu16(&mut body[24..26], 96);
            putu16(&mut body[26..28], 2);
            putu32(&mut body[28..32], DIR_BUF_LEN);
            body[32] = b'*'; body[33] = 0;  /* UTF-16LE "*" */
        }
        let r = do_exchange(CMD_QUERY_DIRECTORY, 34, false);
        if r < 0 { let _ = raw_close(&cr.fid, core::ptr::null_mut()); return r; }
        let st = s.rx_status;
        if st == STATUS_NO_MORE_FILES || st == STATUS_NO_SUCH_FILE { break; }
        if st != STATUS_SUCCESS && st != STATUS_BUFFER_OVERFLOW {
            let e = status_to_err(st);
            let _ = raw_close(&cr.fid, core::ptr::null_mut());
            return e;
        }
        if s.rx_len < 64 + 8 { let _ = raw_close(&cr.fid, core::ptr::null_mut()); return -SMB_E_PROTO; }
        let rbuf = rx();
        let out_off = rdu16(&rbuf[64 + 2..64 + 4]) as usize;
        let out_len = rdu32(&rbuf[64 + 4..64 + 8]) as usize;
        if out_off < 64 || out_off + out_len > s.rx_len {
            let _ = raw_close(&cr.fid, core::ptr::null_mut());
            return -SMB_E_PROTO;
        }
        let mut e = out_off;
        let mut remain = out_len;
        let mut got_any = 0;
        while remain >= 8 {
            let next = rdu32(&rbuf[e..e + 4]) as usize;
            let esz = if next != 0 { next } else { remain };
            if esz < 8 || esz > remain { break; }
            if esz >= 104 {
                let nlen = rdu32(&rbuf[e + 60..e + 64]) as usize;
                let attrs = rdu32(&rbuf[e + 56..e + 60]);
                let fsize = rdu64(&rbuf[e + 40..e + 48]);
                let lwt = rdu64(&rbuf[e + 24..e + 32]);
                if nlen > 0 && 104 + nlen <= esz {
                    let mut nameu8 = [0u8; 512];
                    let mut outn = [0u8; 512];
                    let ncopy = if nlen > nameu8.len() { nameu8.len() & !1usize } else { nlen };
                    let mut k = 0;
                    while k < ncopy { nameu8[k] = rbuf[e + 104 + k]; k += 1; }
                    let olen = u16_to_utf8(&nameu8[0..ncopy], &mut outn);
                    let is_dot = olen == 1 && outn[0] == b'.';
                    let is_dotdot = olen == 2 && outn[0] == b'.' && outn[1] == b'.';
                    if !is_dot && !is_dotdot {
                        let mut isdir: c_int = 0;
                        if (attrs & ATTR_DIRECTORY) != 0 { isdir = 1; }
                        cb(outn.as_ptr() as *const c_char, isdir, fsize, filetime_to_unix(lwt), arg);
                        count += 1;
                        got_any += 1;
                    }
                }
            }
            if next == 0 { break; }
            e += next;
            remain -= next;
        }
        if got_any == 0 && st == STATUS_BUFFER_OVERFLOW {
            let _ = raw_close(&cr.fid, core::ptr::null_mut());
            return -SMB_E_PROTO;
        }
    }
    let _ = raw_close(&cr.fid, core::ptr::null_mut());
    count
}

/* ------------------------------ 信息 / 错误文本 ------------------------------ */
#[no_mangle]
pub unsafe extern "C" fn smb_info(out: *mut SmbInfo) -> c_int {
    if out.is_null() { return -SMB_E_INVAL; }
    let s = sess();
    if !s.session_open { return -SMB_E_INVAL; }
    let o = &mut *out;
    *o = SmbInfo::ZERO;
    o.dialect = s.dialect;
    o.signing_active = if s.signing_active { 1 } else { 0 };
    o.signing_required = if s.signing_required { 1 } else { 0 };
    o.guest = if s.guest { 1 } else { 0 };
    o.encrypt_required = if s.encrypt_required { 1 } else { 0 };
    o.session_id = s.session_id;
    o.tree_id = s.tree_id;
    o.max_read = s.max_read;
    o.max_write = s.max_write;
    let mut i = 0;
    while i < 128 { o.server[i] = s.server[i]; i += 1; }
    i = 0;
    while i < 64 { o.share[i] = s.share[i]; i += 1; }
    0
}

#[no_mangle]
pub unsafe extern "C" fn smb_strerror(code: c_int) -> *const c_char {
    let msg: &str = match code {
        0 => "ok\0",
        SMB_E_IO => "服务器返回错误\0",
        SMB_E_NET => "网络连接失败\0",
        SMB_E_PROTO => "协议/签名错误\0",
        SMB_E_AUTH => "认证失败（用户名或口令错误）\0",
        SMB_E_ACCESS => "权限不足\0",
        SMB_E_NOENT => "文件或目录不存在\0",
        SMB_E_EXIST => "文件或目录已存在\0",
        SMB_E_NOTDIR => "不是目录\0",
        SMB_E_ISDIR => "目标是目录\0",
        SMB_E_NOSPC => "共享空间不足\0",
        SMB_E_UNSUPPORTED => "不支持的操作（可能要求 SMB3 加密）\0",
        SMB_E_SHARE => "共享不存在或已断开\0",
        SMB_E_TOO_MANY => "打开文件过多\0",
        SMB_E_INVAL => "参数非法\0",
        SMB_E_TIMEOUT => "等待服务器响应超时\0",
        SMB_E_NOTEMPTY => "目录非空\0",
        SMB_E_SHARE_BUSY => "文件被占用\0",
        _ => "未知错误\0",
    };
    msg.as_ptr() as *const c_char
}
