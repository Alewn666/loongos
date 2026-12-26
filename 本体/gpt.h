/* LoongOS 通用 GPT 分区表驱动（gpt）
 * ------------------------------------------------------------------------
 * 层次：disk(NVMe/virtio-blk/virtio-scsi) → PART(GPT) → FS(loongfs)
 * ------------------------------------------------------------------------
 * 「通用」的含义：
 *   1) 不绑定任何具体磁盘驱动，只通过 blkdev.h 的 blk_* 门面读写 LBA，
 *      因此 virtio-blk / virtio-scsi / NVMe / 未来新增盘驱动全部自动支持；
 *   2) 同时支持 blk_select(n) 选中的目标盘（与安装器的多盘选择一致）；
 *   3) 遵循 UEFI Specification 2.x 的 GUID Partition Table：
 *      LBA0 保护性 MBR、LBA1 主头、128×128B 分区项数组、末扇区备份头、
 *      两套 CRC32 校验、主表损坏时自动从备份表恢复；
 *   4) 纯 C + 单 512B 扇区缓冲，不缓存整张分区表，不占动态堆，
 *      宿主可单元测试（只需桩 blk_read/blk_write/blk_present/
 *      blk_capacity_sectors 即可链接 gpt.c）。
 *
 * 刻意不改动既有 install / disks 命令与启动日志，保证 29 条行为基线零扰动；
 * 新能力通过独立 `gpt` 命令暴露。
 */

#ifndef LOONGOS_GPT_H
#define LOONGOS_GPT_H

#include "loongos.h"

#define GPT_SECTOR          512u
#define GPT_HEADER_SIZE     92u              /* UEFI 2.x GPT 头固定 92 字节 */
#define GPT_ENTRY_SIZE      128u
#define GPT_DEFAULT_ENTRIES 128u             /* 标准分区项数 */
#define GPT_MAX_PARTS       128
#define GPT_HDR_SIG         "EFI PART"
#define GPT_REVISION        0x00010000u      /* UEFI 1.x/2.x 均可解析 */

/* 保护性 MBR 中的 GPT 分区类型 */
#define GPT_PROTECTIVE_TYPE 0xEEu

/* 常见分区类型 GUID（原始 16 字节，按 GPT 规范存储） */
/* EFI System Partition: C12A7328-F81F-11D2-BA4B-00A0C93EC93B */
extern const u8 GPT_TYPE_ESP[16];
/* Microsoft Basic Data: EBD0A0A2-B9E5-4433-87C0-68B6B72699C7 */
extern const u8 GPT_TYPE_BASIC[16];
/* Linux filesystem: 0FC63DAF-8483-4772-8E79-3D69D8477DE4 */
extern const u8 GPT_TYPE_LINUX[16];
/* LoongOS 数据分区: 4C4F4F4E-674F-534F-4C4F-4F534C4F4F53 */
extern const u8 GPT_TYPE_LOONGOS[16];

/* 分区属性位（UEFI 规范 Table 20） */
#define GPT_ATTR_REQUIRED     (1ull << 0)
#define GPT_ATTR_NO_BLOCKIO   (1ull << 1)
#define GPT_ATTR_LEGACY_BOOT  (1ull << 2)
#define GPT_ATTR_READONLY     (1ull << 60)
#define GPT_ATTR_HIDDEN       (1ull << 62)
#define GPT_ATTR_NO_AUTOMOUNT (1ull << 63)

/* 探测结果码 */
#define GPT_OK               0
#define GPT_ERR_NO_disk     -1              /* 无块设备 / 无 GPT 签名 */
#define GPT_ERR_IO          -2              /* 读盘失败 */
#define GPT_ERR_HEADER      -3              /* 主/备头均非法 */
#define GPT_ERR_CRC         -4              /* 头与分区数组 CRC 均失败 */

/* 内核友好的紧凑分区视图（按需从盘上读取，不缓存整张表） */
struct gpt_part {
    u8   type[16];                          /* 类型 GUID */
    u8   guid[16];                          /* 分区唯一 GUID */
    u64  first_lba;
    u64  last_lba;
    u64  attr;
    char name[36];                          /* UTF-16LE 转 ASCII，'?' 代替非 ASCII */
};

/* 头信息摘要（探测时缓存，便于打印诊断） */
struct gpt_info {
    u32  revision;
    u32  header_size;
    u32  num_entries;
    u32  entry_size;
    u64  current_lba;
    u64  alternate_lba;
    u64  first_usable_lba;
    u64  last_usable_lba;
    u64  entry_lba;
    u64  disk_cap;
    u32  entries_crc;
    int  recovered;                         /* 1 = 主表损坏，从备份表恢复 */
    int  protective_mbr;                    /* 1 = LBA0 有 0xEE 保护性 MBR */
    int  nparts;                            /* 有效分区数 */
};

/* ---- 探测与查询 ---- */
int                 gpt_probe(void);
int                 gpt_valid(void);
const struct gpt_info *gpt_info_get(void);
int                 gpt_count(void);
int                 gpt_part(int idx, struct gpt_part *out);   /* 0=成功, -1=越界, -2=IO */
int                 gpt_is_type(const struct gpt_part *p, const u8 guid[16]);
int                 gpt_is_esp(const struct gpt_part *p);
int                 gpt_find_type(const u8 guid[16]);          /* 返回首个匹配下标或 -1 */
int                 gpt_find_name(const char *name);           /* 不区分大小写，或 -1 */
u64                 gpt_part_sectors(const struct gpt_part *p);

/* ---- 挂载分区到 LoongOS 文件系统 ---- */
int                 gpt_mount(int idx);                        /* 0=成功 */

/* ---- 创建标准 GPT（保护性 MBR + 主/备头 + 128 项数组 + ESP/数据分区）----
 * 只写 LBA0、LBA1、分区数组主/备扇区与末扇区备份头，不抹数据区。
 * esp_lba/esp_sec: ESP 分区起点与扇区数；data_lba/data_sec: 数据分区。
 * 分区指针为 0 时跳过该分区；返回 0 成功。 */
int                 gpt_create(u64 esp_lba, u32 esp_sec, u64 data_lba, u64 data_sec);

/* ---- 工具（导出供宿主单测）---- */
u32                 gpt_crc32(const void *buf, u32 len);
void                gpt_guid_to_str(const u8 guid[16], char out[37]);
void                gpt_str_to_guid(const char *s, u8 out[16]);

#endif /* LOONGOS_GPT_H */
