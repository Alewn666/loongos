/* LoongOS 通用 GPT 分区表驱动实现
 * ------------------------------------------------------------------------
 * 规范：UEFI Specification 2.x, §5.3 GUID Partition Table
 * 分层：只依赖 blkdev.h 的 blk_* 门面，不认识具体磁盘驱动；
 *       挂载分区时调用 fs_mount_disk()，不修改 fs.c / install 行为。
 *
 * 设计取舍（与内核空间预算守卫兼容）：
 *   - 全驱动只有 1 个 512B 扇区缓冲 + 1 份小的头摘要，不缓存 128×128B 分区表；
 *     分区项按需读 1 个扇区（每扇区 4 项）解码，故 .bss 开销 < 1KB，
 *     不会把 .nvmedma 推过 4KB 边界、吃掉 USER_BASE 余量；
 *   - CRC32 表放 .rodata（1KB），不占 .bss；
 *   - 全部多字节字段手工小端读写，不依赖编译器对齐/字节序假设（-mstrict-align）。
 */

#include "gpt.h"
#include "blkdev.h"
#include "fs.h"

/* ---------------- 常见类型 GUID（UEFI 原始 16 字节：前三段小端） ---------------- */
/* EFI System Partition: C12A7328-F81F-11D2-BA4B-00A0C93EC93B */
const u8 GPT_TYPE_ESP[16] = {
    0x28,0x73,0x2A,0xC1,0x1F,0xF8,0xD2,0x11,0xBA,0x4B,0x00,0xA0,0xC9,0x3E,0xC9,0x3B
};
/* Microsoft Basic Data: EBD0A0A2-B9E5-4433-87C0-68B6B72699C7 */
const u8 GPT_TYPE_BASIC[16] = {
    0xA2,0xA0,0xD0,0xEB,0xE5,0xB9,0x33,0x44,0x87,0xC0,0x68,0xB6,0xB7,0x26,0x99,0xC7
};
/* Linux filesystem: 0FC63DAF-8483-4772-8E79-3D69D8477DE4 */
const u8 GPT_TYPE_LINUX[16] = {
    0xAF,0x3D,0xC6,0x0F,0x83,0x84,0x72,0x47,0x8E,0x79,0x3D,0x69,0xD8,0x47,0x7D,0xE4
};
/* LoongOS 数据分区: 4C4F4F4E-674F-534F-4C4F-4F534C4F4F53 */
const u8 GPT_TYPE_LOONGOS[16] = {
    0x4E,0x4F,0x4F,0x4C,0x4F,0x67,0x4F,0x53,0x4C,0x4F,0x4F,0x53,0x4C,0x4F,0x4F,0x53
};

/* ---------------- 最小内存/字符串工具（freestanding） ---------------- */
static void gpt_memset(void *p, int v, u32 n)
{
    u8 *d = (u8 *)p;
    for (u32 i = 0; i < n; i++) d[i] = (u8)v;
}
static void gpt_memcpy(void *d, const void *s, u32 n)
{
    u8 *dst = (u8 *)d;
    const u8 *src = (const u8 *)s;
    for (u32 i = 0; i < n; i++) dst[i] = src[i];
}
static int gpt_memcmp(const void *a, const void *b, u32 n)
{
    const u8 *x = (const u8 *)a, *y = (const u8 *)b;
    for (u32 i = 0; i < n; i++) if (x[i] != y[i]) return x[i] - y[i];
    return 0;
}
static int gpt_is_zero(const u8 *p, u32 n)
{
    for (u32 i = 0; i < n; i++) if (p[i]) return 0;
    return 1;
}
static int gpt_tolower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
static int gpt_strieq(const char *a, const char *b)
{
    while (*a && *b) {
        if (gpt_tolower((unsigned char)*a) != gpt_tolower((unsigned char)*b)) return 0;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

/* ---------------- 小端编解码 ---------------- */
static u16 rd16(const u8 *p) { return (u16)p[0] | ((u16)p[1] << 8); }
static u32 rd32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static u64 rd64(const u8 *p)
{
    return (u64)rd32(p) | ((u64)rd32(p + 4) << 32);
}
static void wr16(u8 *p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void wr32(u8 *p, u32 v)
{
    p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24);
}
static void wr64(u8 *p, u64 v) { wr32(p, (u32)v); wr32(p + 4, (u32)(v >> 32)); }

/* ---------------- CRC32 (IEEE 802.3, poly 0xEDB88320) ---------------- */
static const u32 gpt_crc_tab[256] = {
    0x00000000u,0x77073096u,0xEE0E612Cu,0x990951BAu,0x076DC419u,0x706AF48Fu,0xE963A535u,0x9E6495A3u,
    0x0EDB8832u,0x79DCB8A4u,0xE0D5E91Eu,0x97D2D988u,0x09B64C2Bu,0x7EB17CBDu,0xE7B82D07u,0x90BF1D91u,
    0x1DB71064u,0x6AB020F2u,0xF3B97148u,0x84BE41DEu,0x1ADAD47Du,0x6DDDE4EBu,0xF4D4B551u,0x83D385C7u,
    0x136C9856u,0x646BA8C0u,0xFD62F97Au,0x8A65C9ECu,0x14015C4Fu,0x63066CD9u,0xFA0F3D63u,0x8D080DF5u,
    0x3B6E20C8u,0x4C69105Eu,0xD56041E4u,0xA2677172u,0x3C03E4D1u,0x4B04D447u,0xD20D85FDu,0xA50AB56Bu,
    0x35B5A8FAu,0x42B2986Cu,0xDBBBC9D6u,0xACBCF940u,0x32D86CE3u,0x45DF5C75u,0xDCD60DCFu,0xABD13D59u,
    0x26D930ACu,0x51DE003Au,0xC8D75180u,0xBFD06116u,0x21B4F4B5u,0x56B3C423u,0xCFBA9599u,0xB8BDA50Fu,
    0x2802B89Eu,0x5F058808u,0xC60CD9B2u,0xB10BE924u,0x2F6F7C87u,0x58684C11u,0xC1611DABu,0xB6662D3Du,
    0x76DC4190u,0x01DB7106u,0x98D220BCu,0xEFD5102Au,0x71B18589u,0x06B6B51Fu,0x9FBFE4A5u,0xE8B8D433u,
    0x7807C9A2u,0x0F00F934u,0x9609A88Eu,0xE10E9818u,0x7F6A0DBBu,0x086D3D2Du,0x91646C97u,0xE6635C01u,
    0x6B6B51F4u,0x1C6C6162u,0x856530D8u,0xF262004Eu,0x6C0695EDu,0x1B01A57Bu,0x8208F4C1u,0xF50FC457u,
    0x65B0D9C6u,0x12B7E950u,0x8BBEB8EAu,0xFCB9887Cu,0x62DD1DDFu,0x15DA2D49u,0x8CD37CF3u,0xFBD44C65u,
    0x4DB26158u,0x3AB551CEu,0xA3BC0074u,0xD4BB30E2u,0x4ADFA541u,0x3DD895D7u,0xA4D1C46Du,0xD3D6F4FBu,
    0x4369E96Au,0x346ED9FCu,0xAD678846u,0xDA60B8D0u,0x44042D73u,0x33031DE5u,0xAA0A4C5Fu,0xDD0D7CC9u,
    0x5005713Cu,0x270241AAu,0xBE0B1010u,0xC90C2086u,0x5768B525u,0x206F85B3u,0xB966D409u,0xCE61E49Fu,
    0x5EDEF90Eu,0x29D9C998u,0xB0D09822u,0xC7D7A8B4u,0x59B33D17u,0x2EB40D81u,0xB7BD5C3Bu,0xC0BA6CADu,
    0xEDB88320u,0x9ABFB3B6u,0x03B6E20Cu,0x74B1D29Au,0xEAD54739u,0x9DD277AFu,0x04DB2615u,0x73DC1683u,
    0xE3630B12u,0x94643B84u,0x0D6D6A3Eu,0x7A6A5AA8u,0xE40ECF0Bu,0x9309FF9Du,0x0A00AE27u,0x7D079EB1u,
    0xF00F9344u,0x8708A3D2u,0x1E01F268u,0x6906C2FEu,0xF762575Du,0x806567CBu,0x196C3671u,0x6E6B06E7u,
    0xFED41B76u,0x89D32BE0u,0x10DA7A5Au,0x67DD4ACCu,0xF9B9DF6Fu,0x8EBEEFF9u,0x17B7BE43u,0x60B08ED5u,
    0xD6D6A3E8u,0xA1D1937Eu,0x38D8C2C4u,0x4FDFF252u,0xD1BB67F1u,0xA6BC5767u,0x3FB506DDu,0x48B2364Bu,
    0xD80D2BDAu,0xAF0A1B4Cu,0x36034AF6u,0x41047A60u,0xDF60EFC3u,0xA867DF55u,0x316E8EEFu,0x4669BE79u,
    0xCB61B38Cu,0xBC66831Au,0x256FD2A0u,0x5268E236u,0xCC0C7795u,0xBB0B4703u,0x220216B9u,0x5505262Fu,
    0xC5BA3BBEu,0xB2BD0B28u,0x2BB45A92u,0x5CB36A04u,0xC2D7FFA7u,0xB5D0CF31u,0x2CD99E8Bu,0x5BDEAE1Du,
    0x9B64C2B0u,0xEC63F226u,0x756AA39Cu,0x026D930Au,0x9C0906A9u,0xEB0E363Fu,0x72076785u,0x05005713u,
    0x95BF4A82u,0xE2B87A14u,0x7BB12BAEu,0x0CB61B38u,0x92D28E9Bu,0xE5D5BE0Du,0x7CDCEFB7u,0x0BDBDF21u,
    0x86D3D2D4u,0xF1D4E242u,0x68DDB3F8u,0x1FDA836Eu,0x81BE16CDu,0xF6B9265Bu,0x6FB077E1u,0x18B74777u,
    0x88085AE6u,0xFF0F6A70u,0x66063BCAu,0x11010B5Cu,0x8F659EFFu,0xF862AE69u,0x616BFFD3u,0x166CCF45u,
    0xA00AE278u,0xD70DD2EEu,0x4E048354u,0x3903B3C2u,0xA7672661u,0xD06016F7u,0x4969474Du,0x3E6E77DBu,
    0xAED16A4Au,0xD9D65ADCu,0x40DF0B66u,0x37D83BF0u,0xA9BCAE53u,0xDEBB9EC5u,0x47B2CF7Fu,0x30B5FFE9u,
    0xBDBDF21Cu,0xCABAC28Au,0x53B39330u,0x24B4A3A6u,0xBAD03605u,0xCDD70693u,0x54DE5729u,0x23D967BFu,
    0xB3667A2Eu,0xC4614AB8u,0x5D681B02u,0x2A6F2B94u,0xB40BBE37u,0xC30C8EA1u,0x5A05DF1Bu,0x2D02EF8Du
};

u32 gpt_crc32(const void *buf, u32 len)
{
    const u8 *p = (const u8 *)buf;
    u32 crc = 0xFFFFFFFFu;
    for (u32 i = 0; i < len; i++)
        crc = gpt_crc_tab[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

/* ---------------- 内部状态（.bss 极小） ---------------- */
static u8 gpt_sec[GPT_SECTOR];               /* 唯一扇区 I/O 缓冲 */
static struct gpt_info gpt_st;               /* 探测成功的头摘要 */
static int gpt_ready = 0;                    /* 显式非零初值不可用，靠 gpt_probe 重置 */

/* 逐扇区流式 CRC，避免缓存整个分区数组 */
static int gpt_crc_lba_range(u64 lba, u32 nsec, u32 *out)
{
    u32 crc = 0xFFFFFFFFu;
    for (u32 i = 0; i < nsec; i++) {
        if (blk_read(lba + i, gpt_sec, 1) != 0) return -1;
        for (u32 j = 0; j < GPT_SECTOR; j++)
            crc = gpt_crc_tab[(crc ^ gpt_sec[j]) & 0xFFu] ^ (crc >> 8);
    }
    *out = crc ^ 0xFFFFFFFFu;
    return 0;
}

/* 从 512B 扇区解析 GPT 头，做全部静态合法性检查 */
static int gpt_parse_header(const u8 *b, u64 cap, int is_backup, struct gpt_info *o)
{
    if (cap < 2) return -1;
    if (gpt_memcmp(b, GPT_HDR_SIG, 8) != 0) return -1;
    u32 rev = rd32(b + 8);
    u32 hsz = rd32(b + 12);
    if (rev != GPT_REVISION && (rev >> 16) > 2) return -1;
    if (hsz < GPT_HEADER_SIZE || hsz > GPT_SECTOR) return -1;
    u64 want_lba = is_backup ? cap - 1 : 1;
    u64 alt_lba  = is_backup ? 1 : cap - 1;
    if (rd64(b + 24) != want_lba) return -1;
    if (rd64(b + 32) != alt_lba)  return -1;

    u32 crc_stored = rd32(b + 16);
    u8 tmp[GPT_SECTOR];
    gpt_memcpy(tmp, b, GPT_SECTOR);
    wr32(tmp + 16, 0);
    if (gpt_crc32(tmp, hsz) != crc_stored) return -2; /* 头 CRC 失败 */

    u64 first = rd64(b + 40), last = rd64(b + 48);
    u64 elba  = rd64(b + 72);
    u32 nent  = rd32(b + 80), esz = rd32(b + 84);
    if (first < 2 || last < first || last > cap - 1) return -1;
    if (esz != GPT_ENTRY_SIZE || nent == 0 || nent > 4096) return -1;
    u64 array_sec = ((u64)nent * esz) / GPT_SECTOR;
    if (((u64)nent * esz) % GPT_SECTOR) return -1;
    /* 分区数组位于 first_usable_lba 之前（主:LBA2..33）或 last_usable_lba 之后
       （备份:cap-33..cap-2），不得与头扇区重叠或越过盘尾。 */
    if (elba < 2 || elba + array_sec > cap - 1) return -1;
    if (!is_backup && elba + array_sec > first) return -1;
    if (is_backup && elba <= last) return -1;

    gpt_memset(o, 0, sizeof(*o));
    o->revision        = rev;
    o->header_size     = hsz;
    o->current_lba     = want_lba;
    o->alternate_lba   = alt_lba;
    o->first_usable_lba= first;
    o->last_usable_lba = last;
    o->entry_lba       = elba;
    o->num_entries     = nent;
    o->entry_size      = esz;
    o->entries_crc     = rd32(b + 88);
    o->disk_cap        = cap;
    return 0;
}

/* 计算当前分区数组中有效分区个数（不缓存内容） */
static int gpt_count_entries(const struct gpt_info *info)
{
    u32 per_sec = GPT_SECTOR / info->entry_size;
    u32 nsec = (info->num_entries + per_sec - 1) / per_sec;
    int n = 0;
    for (u32 s = 0; s < nsec; s++) {
        if (blk_read(info->entry_lba + s, gpt_sec, 1) != 0) return -1;
        for (u32 k = 0; k < per_sec; k++) {
            const u8 *e = gpt_sec + k * info->entry_size;
            u32 idx = s * per_sec + k;
            if (idx >= info->num_entries) break;
            u64 first = rd64(e + 32), last = rd64(e + 40);
            if (gpt_is_zero(e, 16)) continue;                 /* 未使用项 */
            if (first < info->first_usable_lba || last > info->last_usable_lba || first > last)
                continue;                                     /* 非法范围 */
            n++;
        }
    }
    return n;
}

int gpt_probe(void)
{
    gpt_ready = 0;
    gpt_memset(&gpt_st, 0, sizeof(gpt_st));
    if (!blk_present()) return GPT_ERR_NO_disk;
    u64 cap = blk_capacity_sectors();
    if (cap < 34 + 2) return GPT_ERR_NO_disk;

    /* 1) LBA0 保护性 MBR 检查（诊断信息，不强制：裸 GPT 也应能识别） */
    if (blk_read(0, gpt_sec, 1) == 0) {
        if (gpt_sec[510] == 0x55 && gpt_sec[511] == 0xAA &&
            gpt_sec[446 + 4] == GPT_PROTECTIVE_TYPE)
            gpt_st.protective_mbr = 1;
    }

    /* 2) 主 GPT 头 LBA1 + 主分区数组 */
    int pmbr = gpt_st.protective_mbr;
    int hdr_rc = GPT_ERR_HEADER, crc_rc = GPT_ERR_CRC, sig_seen = 0;
    if (blk_read(1, gpt_sec, 1) == 0) {
        if (gpt_memcmp(gpt_sec, GPT_HDR_SIG, 8) == 0) sig_seen = 1;
        struct gpt_info h;
        int r = gpt_parse_header(gpt_sec, cap, 0, &h);
        if (r == 0) {
            u32 nsec = ((u64)h.num_entries * h.entry_size) / GPT_SECTOR;
            u32 crc = 0;
            int cr = gpt_crc_lba_range(h.entry_lba, nsec, &crc);
            if (cr == 0 && crc == h.entries_crc) {
                h.recovered = 0;
                h.protective_mbr = pmbr;
                gpt_st = h;
                gpt_ready = 1;
                gpt_st.nparts = gpt_count_entries(&gpt_st);
                return GPT_OK;
            }
            if (cr != 0) hdr_rc = GPT_ERR_IO;
            crc_rc = GPT_ERR_CRC;
        } else if (r == -2) hdr_rc = GPT_ERR_CRC;
    } else {
        hdr_rc = GPT_ERR_IO;
    }

    /* 3) 主表损坏 → 尝试末扇区备份头 + 备份分区数组 */
    if (blk_read(cap - 1, gpt_sec, 1) == 0) {
        if (gpt_memcmp(gpt_sec, GPT_HDR_SIG, 8) == 0) sig_seen = 1;
        struct gpt_info h;
        int r = gpt_parse_header(gpt_sec, cap, 1, &h);
        if (r == 0) {
            u32 nsec = ((u64)h.num_entries * h.entry_size) / GPT_SECTOR;
            u32 crc = 0;
            if (gpt_crc_lba_range(h.entry_lba, nsec, &crc) == 0 && crc == h.entries_crc) {
                h.recovered = 1;
                h.protective_mbr = pmbr;
                gpt_st = h;
                gpt_ready = 1;
                gpt_st.nparts = gpt_count_entries(&gpt_st);
                return GPT_OK;
            }
        }
    }
    if (hdr_rc == GPT_ERR_IO) return GPT_ERR_IO;
    if (!sig_seen) return GPT_ERR_NO_disk;      /* 主/备头都没有 EFI PART 签名 */
    return crc_rc;
}

int gpt_valid(void)                          { return gpt_ready; }
const struct gpt_info *gpt_info_get(void)    { return gpt_ready ? &gpt_st : 0; }
int gpt_count(void)                          { return gpt_ready ? gpt_st.nparts : 0; }

/* UTF-16LE 名称解码为 ASCII（不可打印字符统一 '?'） */
static void gpt_decode_name(const u8 *raw, char out[36])
{
    int n = 0;
    for (int i = 0; i < 36; i++) {
        u16 c = rd16(raw + i * 2);
        if (c == 0) break;                      /* UTF-16LE NUL 结束 */
        out[n++] = (c >= 0x20 && c <= 0x7E) ? (char)c : '?';
    }
    while (n > 0 && out[n - 1] == ' ') n--;     /* 去尾部空格 */
    out[n] = 0;
}

int gpt_part(int idx, struct gpt_part *out)
{
    if (!gpt_ready || idx < 0 || (u32)idx >= gpt_st.num_entries) return -1;
    u32 per_sec = GPT_SECTOR / gpt_st.entry_size;
    if (blk_read(gpt_st.entry_lba + (u32)idx / per_sec, gpt_sec, 1) != 0) return -2;
    const u8 *e = gpt_sec + ((u32)idx % per_sec) * gpt_st.entry_size;
    gpt_memset(out, 0, sizeof(*out));
    gpt_memcpy(out->type, e, 16);
    gpt_memcpy(out->guid, e + 16, 16);
    out->first_lba = rd64(e + 32);
    out->last_lba  = rd64(e + 40);
    out->attr      = rd64(e + 48);
    gpt_decode_name(e + 56, out->name);
    return 0;
}

int gpt_is_type(const struct gpt_part *p, const u8 guid[16])
{
    return p && gpt_memcmp(p->type, guid, 16) == 0 && !gpt_is_zero(guid, 16);
}
int gpt_is_esp(const struct gpt_part *p) { return gpt_is_type(p, GPT_TYPE_ESP); }
u64 gpt_part_sectors(const struct gpt_part *p)
{
    return (p && p->last_lba >= p->first_lba) ? (p->last_lba - p->first_lba + 1) : 0;
}

int gpt_find_type(const u8 guid[16])
{
    if (!gpt_ready || gpt_is_zero(guid, 16)) return -1;
    for (u32 i = 0; i < gpt_st.num_entries; i++) {
        struct gpt_part p;
        if (gpt_part((int)i, &p) != 0) return -1;
        if (gpt_is_type(&p, guid)) return (int)i;
    }
    return -1;
}

int gpt_find_name(const char *name)
{
    if (!gpt_ready || !name || !*name) return -1;
    for (u32 i = 0; i < gpt_st.num_entries; i++) {
        struct gpt_part p;
        if (gpt_part((int)i, &p) != 0) return -1;
        if (gpt_strieq(p.name, name)) return (int)i;
    }
    return -1;
}

int gpt_mount(int idx)
{
    struct gpt_part p;
    if (gpt_part(idx, &p) != 0) return -1;
    u64 sec = gpt_part_sectors(&p);
    if (sec < 8) return -2;
    u64 nblocks = (sec * GPT_SECTOR) / 4096u;   /* fs 层一块 = 4KB */
    if (nblocks > 32768u) nblocks = 32768u;     /* fs 位图上限 */
    return fs_mount_disk(p.first_lba, (u32)nblocks);
}

/* ---------------- GUID 文本转换 ---------------- */
static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
void gpt_guid_to_str(const u8 guid[16], char out[37])
{
    static const char *H = "0123456789ABCDEF";
    /* 规范文本顺序：前 3 段小端，后 2 段大端 */
    int k = 0;
    for (int i = 3; i >= 0; i--) { out[k++] = H[guid[i] >> 4]; out[k++] = H[guid[i] & 15]; }
    out[k++] = '-';
    for (int i = 5; i >= 4; i--) { out[k++] = H[guid[i] >> 4]; out[k++] = H[guid[i] & 15]; }
    out[k++] = '-';
    for (int i = 7; i >= 6; i--) { out[k++] = H[guid[i] >> 4]; out[k++] = H[guid[i] & 15]; }
    out[k++] = '-';
    for (int i = 8; i < 10; i++) { out[k++] = H[guid[i] >> 4]; out[k++] = H[guid[i] & 15]; }
    out[k++] = '-';
    for (int i = 10; i < 16; i++) { out[k++] = H[guid[i] >> 4]; out[k++] = H[guid[i] & 15]; }
    out[k] = 0;
}
void gpt_str_to_guid(const char *s, u8 out[16])
{
    gpt_memset(out, 0, 16);
    if (!s) return;
    u8 tmp[32];
    int n = 0;
    for (int i = 0; s[i] && n < 32; i++) {
        if (s[i] == '-' || s[i] == '{' || s[i] == '}') continue;
        int h = hexval(s[i]);
        if (h < 0) { gpt_memset(out, 0, 16); return; }
        tmp[n++] = (u8)h;
    }
    if (n != 32) { gpt_memset(out, 0, 16); return; }
    u8 b[16];
    for (int i = 0; i < 16; i++) b[i] = (u8)((tmp[2*i] << 4) | tmp[2*i+1]);
    /* 文本 → 原始字节：前 3 段反转，后 2 段保持 */
    out[0]=b[3]; out[1]=b[2]; out[2]=b[1]; out[3]=b[0];
    out[4]=b[5]; out[5]=b[4]; out[6]=b[7]; out[7]=b[6];
    for (int i = 8; i < 16; i++) out[i] = b[i];
}

/* ---------------- 创建标准 GPT ---------------- */
static void gpt_make_guid(u8 out[16], u64 seed)
{
    /* 确定性伪随机 GUID（避免全 0 / 依赖时间源），测试可复现 */
    u64 x = seed ^ 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < 2; i++) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        wr64(out + i * 8, x);
    }
    out[6] = (u8)((out[6] & 0x0F) | 0x40);      /* GUID version 4 */
    out[8] = (u8)((out[8] & 0x3F) | 0x80);      /* variant RFC 4122 */
}

static int gpt_encode_entry(u8 *e, const u8 type[16], u64 first, u64 last,
                            u64 attr, const char *name, u64 guid_seed)
{
    gpt_memset(e, 0, GPT_ENTRY_SIZE);
    gpt_memcpy(e, type, 16);
    gpt_make_guid(e + 16, guid_seed);
    wr64(e + 32, first);
    wr64(e + 40, last);
    wr64(e + 48, attr);
    for (int i = 0; name[i] && i < 36; i++) wr16(e + 56 + i * 2, (u16)(u8)name[i]);
    return 0;
}

static void gpt_fill_header(u8 *b, u64 cap, u64 elba, u32 nent, u32 entries_crc, int is_backup)
{
    gpt_memset(b, 0, GPT_SECTOR);
    gpt_memcpy(b, GPT_HDR_SIG, 8);
    wr32(b + 8,  GPT_REVISION);
    wr32(b + 12, GPT_HEADER_SIZE);
    wr32(b + 16, 0);                            /* header_crc32，填完内容后算 */
    wr32(b + 20, 0);
    wr64(b + 24, is_backup ? cap - 1 : 1);
    wr64(b + 32, is_backup ? 1 : cap - 1);
    wr64(b + 40, 2048);                         /* first_usable_lba = 1MB 对齐 */
    wr64(b + 48, cap - 34);                     /* last_usable_lba */
    gpt_make_guid(b + 56, 0x4C4F4F4E47534F4Full ^ cap);
    wr64(b + 72, elba);
    wr32(b + 80, nent);
    wr32(b + 84, GPT_ENTRY_SIZE);
    wr32(b + 88, entries_crc);
    wr32(b + 16, gpt_crc32(b, GPT_HEADER_SIZE));
}

int gpt_create(u64 esp_lba, u32 esp_sec, u64 data_lba, u64 data_sec)
{
    gpt_ready = 0;
    if (!blk_present()) return GPT_ERR_NO_disk;
    u64 cap = blk_capacity_sectors();
    if (cap < 2048 + 34 + 1) return -1;             /* 盘太小 */
    u64 first_usable = 2048, last_usable = cap - 34;
    const u32 nent = GPT_DEFAULT_ENTRIES;
    const u32 per_sec = GPT_SECTOR / GPT_ENTRY_SIZE;   /* 4 */
    const u32 array_sec = nent / per_sec;              /* 32 */
    const u64 pri_lba = 2, bak_lba = cap - 1 - array_sec;

    /* 参数合法性校验：均在可用范围内、不重叠 */
    if (esp_sec) {
        if (esp_lba < first_usable || esp_lba + esp_sec - 1 > last_usable) return -2;
    }
    if (data_sec) {
        if (data_lba < first_usable || data_lba + data_sec - 1 > last_usable) return -2;
    }
    if (esp_sec && data_sec &&
        !(esp_lba + esp_sec <= data_lba || data_lba + data_sec <= esp_lba)) return -2;

    /* 1) LBA0 保护性 MBR（类型 0xEE，覆盖到 GPT 备份区之前或 2^32-1） */
    gpt_memset(gpt_sec, 0, GPT_SECTOR);
    gpt_sec[446 + 4] = GPT_PROTECTIVE_TYPE;
    u64 psize = cap - 1;
    if (psize > 0xFFFFFFFFull) psize = 0xFFFFFFFFull;
    wr32(gpt_sec + 446 + 8, 1);
    wr32(gpt_sec + 446 + 12, (u32)psize);
    gpt_sec[510] = 0x55; gpt_sec[511] = 0xAA;
    if (blk_write(0, gpt_sec, 1) != 0) return GPT_ERR_IO;

    /* 2) 逐扇区生成 128 项分区数组，同时算 entries_crc，并写主/备份两份 */
    u32 crc = 0xFFFFFFFFu;
    for (u32 s = 0; s < array_sec; s++) {
        gpt_memset(gpt_sec, 0, GPT_SECTOR);
        for (u32 k = 0; k < per_sec; k++) {
            u32 idx = s * per_sec + k;
            u8 *e = gpt_sec + k * GPT_ENTRY_SIZE;
            if (idx == 0 && esp_sec)
                gpt_encode_entry(e, GPT_TYPE_ESP, esp_lba, esp_lba + esp_sec - 1,
                                 GPT_ATTR_REQUIRED | GPT_ATTR_LEGACY_BOOT, "EFI System",
                                 0x1000 + idx);
            else if (idx == 1 && data_sec)
                gpt_encode_entry(e, GPT_TYPE_LOONGOS, data_lba, data_lba + data_sec - 1,
                                 0, "LoongOS Data", 0x2000 + idx);
        }
        for (u32 j = 0; j < GPT_SECTOR; j++)
            crc = gpt_crc_tab[(crc ^ gpt_sec[j]) & 0xFFu] ^ (crc >> 8);
        if (blk_write(pri_lba + s, gpt_sec, 1) != 0) return GPT_ERR_IO;
        if (blk_write(bak_lba + s, gpt_sec, 1) != 0) return GPT_ERR_IO;
    }
    crc ^= 0xFFFFFFFFu;

    /* 3) 主头 LBA1 + 备份头 LBA(cap-1) */
    gpt_fill_header(gpt_sec, cap, pri_lba, nent, crc, 0);
    if (blk_write(1, gpt_sec, 1) != 0) return GPT_ERR_IO;
    gpt_fill_header(gpt_sec, cap, bak_lba, nent, crc, 1);
    if (blk_write(cap - 1, gpt_sec, 1) != 0) return GPT_ERR_IO;

    gpt_ready = 0;                              /* 强制下次 gpt_probe 重新校验 */
    return GPT_OK;
}
