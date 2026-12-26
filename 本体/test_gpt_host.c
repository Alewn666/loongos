/* 宿主单元测试：通用 GPT 分区表驱动（rust/gpt.rs）
 * 编译：sh rust/build_rust.sh（内部以 test_gpt_host.c + rust/libgpt_host.a 编译并运行）
 * 说明：用内存盘桩 blk_* / fs_mount_disk，Rust 实现无需任何测试专用宏；
 *       C 版对照基线保留在 rust/baseline/gpt.c，两者 1067 行差分逐字节一致。
 */
#include <stdio.h>
#include <string.h>
#include "gpt.h"

#define DISK_SECTORS 32768u         /* 16MB 虚拟盘，可容纳标准 4MB ESP + 数据分区 */
static u8 disk[DISK_SECTORS][512];
static int disk_present = 1;
static int force_io_err = 0;
static u64 last_mount_lba;
static u32 last_mount_nblk;
static int mount_calls;

int blk_present(void) { return disk_present; }
u64 blk_capacity_sectors(void) { return DISK_SECTORS; }
int blk_read(u64 lba, void *buf, u32 nsec)
{
    if (force_io_err || lba + nsec > DISK_SECTORS) return -1;
    memcpy(buf, disk[lba], 512u * nsec);
    return 0;
}
int blk_write(u64 lba, const void *buf, u32 nsec)
{
    if (force_io_err || lba + nsec > DISK_SECTORS) return -1;
    memcpy(disk[lba], buf, 512u * nsec);
    return 0;
}
int fs_mount_disk(u64 part_lba, u32 nblocks)
{
    last_mount_lba = part_lba;
    last_mount_nblk = nblocks;
    mount_calls++;
    return 0;
}

static int fails;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("  FAIL: %s (line %d)\n", (msg), __LINE__); fails++; } \
} while (0)

int main(void)
{
    printf("=== GPT 驱动宿主单元测试 ===\n");

    /* 1. CRC32 标准向量 */
    CHECK(gpt_crc32("123456789", 9) == 0xCBF43926u, "CRC32 IEEE vector");
    CHECK(gpt_crc32("", 0) == 0, "CRC32 empty");

    /* 2. GUID 文本往返（ESP 规范值） */
    char s[37];
    gpt_guid_to_str(GPT_TYPE_ESP, s);
    CHECK(strcmp(s, "C12A7328-F81F-11D2-BA4B-00A0C93EC93B") == 0, "GUID to str");
    u8 g[16];
    gpt_str_to_guid(s, g);
    CHECK(memcmp(g, GPT_TYPE_ESP, 16) == 0, "GUID roundtrip");
    gpt_str_to_guid("not-a-guid", g);
    CHECK(memcmp(g, GPT_TYPE_ESP, 16) != 0, "GUID invalid input");

    /* 3. 空盘 */
    CHECK(gpt_probe() == GPT_ERR_NO_disk, "empty disk -> no GPT");
    CHECK(gpt_valid() == 0 && gpt_count() == 0, "empty disk state");
    disk_present = 0;
    CHECK(gpt_probe() == GPT_ERR_NO_disk, "no disk");
    disk_present = 1;

    /* 4. 创建标准 GPT */
    CHECK(gpt_create(2048, 8192, 10240, DISK_SECTORS - 34 - 10240) == GPT_OK,
          "gpt_create");
    CHECK(disk[0][510] == 0x55 && disk[0][511] == 0xAA, "protective MBR signature");
    CHECK(disk[0][446 + 4] == 0xEE, "protective MBR type 0xEE");

    /* 5. 探测与头校验 */
    CHECK(gpt_probe() == GPT_OK, "gpt_probe after create");
    const struct gpt_info *inf = gpt_info_get();
    CHECK(inf && inf->header_size == 92 && inf->num_entries == 128, "header fields");
    CHECK(inf && inf->entry_size == 128 && inf->entry_lba == 2, "entry geometry");
    CHECK(inf && inf->first_usable_lba == 2048 && inf->last_usable_lba == DISK_SECTORS - 34,
          "usable range");
    CHECK(inf && inf->protective_mbr == 1 && inf->recovered == 0, "primary healthy");
    CHECK(inf && inf->nparts == 2 && gpt_count() == 2, "two partitions");

    /* 6. 分区内容与名称 */
    struct gpt_part p;
    CHECK(gpt_part(0, &p) == 0, "read part 0");
    CHECK(gpt_is_esp(&p) && p.first_lba == 2048 && p.last_lba == 10239, "ESP LBA range");
    CHECK(strcmp(p.name, "EFI System") == 0, "ESP name");
    CHECK(gpt_part(1, &p) == 0, "read part 1");
    CHECK(gpt_is_type(&p, GPT_TYPE_LOONGOS) && p.first_lba == 10240, "LoongOS part");
    CHECK(strcmp(p.name, "LoongOS Data") == 0, "LoongOS name");
    CHECK(gpt_part(2, &p) == 0 && memcmp(p.type, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 16) == 0,
          "unused entry empty");
    CHECK(gpt_part(128, &p) == -1, "entry out of range");
    CHECK(gpt_part(-1, &p) == -1 && gpt_part(128, &p) == -1, "out of range");

    /* 7. 查找 API */
    CHECK(gpt_find_type(GPT_TYPE_ESP) == 0, "find ESP by type");
    CHECK(gpt_find_type(GPT_TYPE_LOONGOS) == 1, "find LoongOS by type");
    CHECK(gpt_find_type(GPT_TYPE_LINUX) == -1, "missing type");
    CHECK(gpt_find_name("loongos data") == 1, "find by name case-insensitive");
    CHECK(gpt_find_name("nope") == -1, "missing name");

    /* 8. 挂载分区 */
    CHECK(gpt_mount(1) == 0 && mount_calls == 1, "gpt_mount call");
    CHECK(last_mount_lba == 10240 && last_mount_nblk == (DISK_SECTORS - 34 - 10240) / 8,
          "gpt_mount LBA/nblocks");
    CHECK(gpt_mount(99) != 0, "gpt_mount invalid");

    /* 9. 主头 CRC 损坏 → 备份头恢复 */
    disk[1][88] ^= 0x01;                        /* 破坏主头 entries_crc 字段 */
    CHECK(gpt_probe() == GPT_OK, "recover from backup header");
    CHECK(gpt_info_get()->recovered == 1, "recovered flag");
    CHECK(gpt_count() == 2 && gpt_find_type(GPT_TYPE_ESP) == 0, "partitions after recovery");

    /* 10. 主分区数组损坏 → 备份表恢复 */
    CHECK(gpt_create(2048, 8192, 10240, DISK_SECTORS - 34 - 10240) == GPT_OK, "recreate");
    disk[2][0] ^= 0xFF;                         /* 破坏主数组第 1 项 */
    CHECK(gpt_probe() == GPT_OK, "recover from backup entry array");
    CHECK(gpt_info_get()->recovered == 1 && gpt_count() == 2, "backup array valid");

    /* 11. 主备头同时损坏 → 明确失败 */
    memset(disk[1], 0, 512);
    memset(disk[DISK_SECTORS - 1], 0, 512);
    CHECK(gpt_probe() != GPT_OK, "both headers broken -> fail");

    /* 12. IO 错误传播 */
    CHECK(gpt_create(2048, 8192, 10240, 1000) == GPT_OK, "recreate for IO test");
    force_io_err = 1;
    CHECK(gpt_probe() == GPT_ERR_IO, "IO error reported");
    force_io_err = 0;

    printf("=== %s (%d failures) ===\n", fails ? "FAIL" : "ALL PASS", fails);
    return fails ? 1 : 0;
}
