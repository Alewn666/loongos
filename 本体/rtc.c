/* LoongOS PL031 墙钟 C 薄门面：仅保留 MMIO 读取与上电探测。
 * 历法换算、时区与格式化已迁至 rust/rtc.rs（对照基线 rust/baseline/rtc.c）。
 */
#include "rtc.h"

extern void rtc_set_valid(int v);

void rtc_init(void)
{
    u32 a = RTC_DR;
    for (volatile u32 spin = 0; spin < 20000u; spin++) { }
    u32 b = RTC_DR;
    rtc_set_valid((a >= 1577836800u && a < 4102444800u && b >= a && b - a <= 2) ? 1 : 0);
}

u64 rtc_now(void) { return rtc_valid() ? (u64)RTC_DR : 0UL; }
