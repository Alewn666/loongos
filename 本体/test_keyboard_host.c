/* LoongOS 键盘核心宿主单测（rust/keyboard.rs）
 * 覆盖：HID 全键位表 / Shift / CapsLock / Ctrl / 方向与编辑键序列 /
 *       Ctrl+Shift+F1 与 F12 热键 / 小键盘 NumLock / 自动重复 / virtio 键码。
 * 由 rust/build_rust.sh 每次构建强制运行；输出打印到 stdout。
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

extern void kbd_core_reset(void);
extern void kbd_core_hid_report(int dev, const unsigned char *rep);
extern void kbd_core_vin_key(int code, int value);
extern void kbd_core_tick(unsigned long long now_us);

static char out[8192];
static int outn;
void kbd_feed(char c)
{
    if (outn < (int)sizeof(out) - 1) out[outn++] = c;
    out[outn] = 0;
}
static int exit_n, shot_n;
void desktop_hotkey_exit(void) { exit_n++; }
void desktop_hotkey_shot(void) { shot_n++; }

static int pass, fail;

static void dump(const char *s, int n)
{
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == 27) printf("\\e");
        else if (c == '\n') printf("\\n");
        else if (c == '\t') printf("\\t");
        else if (c == '\b') printf("\\b");
        else if (c == '\r') printf("\\r");
        else if (c >= 32 && c < 127) putchar(c);
        else printf("\\x%02x", c);
    }
}

static void clear_out(void) { outn = 0; out[0] = 0; }

static void expect_bytes(const char *name, const char *want, int wlen)
{
    if (outn == wlen && memcmp(out, want, (size_t)wlen) == 0) {
        pass++;
        return;
    }
    fail++;
    printf("FAIL %s\n  want(%d)=[", name, wlen); dump(want, wlen);
    printf("]\n  got (%d)=[", outn); dump(out, outn);
    printf("]\n");
}

static void expect(const char *name, const char *want)
{
    expect_bytes(name, want, (int)strlen(want));
}

/* ---- HID 报告构造：mods 是 HID 修饰位图，keys 为 6 键数组（可为 NULL 全松） ---- */
static void rep(int dev, unsigned char mod, const unsigned char *keys)
{
    unsigned char r[8] = {mod, 0, 0, 0, 0, 0, 0, 0};
    if (keys)
        for (int i = 0; i < 6; i++) r[2 + i] = keys[i];
    kbd_core_hid_report(dev, r);
}
static void press1(int dev, unsigned char mod, unsigned char k)
{
    unsigned char ks[6] = {k, 0, 0, 0, 0, 0};
    rep(dev, mod, ks);
}
static void release1(int dev, unsigned char mod)
{
    rep(dev, mod, NULL);
}
static void tap(int dev, unsigned char k)
{
    press1(dev, 0, k);
    release1(dev, 0);
}
static void tapmod(int dev, unsigned char mod, unsigned char k)
{
    press1(dev, mod, k);
    rep(dev, mod, NULL);
    rep(dev, 0, NULL);
}

#define MOD_CTRL  0x01
#define MOD_SHIFT 0x02
#define MOD_ALT   0x04

/* HID usage：a=0x04 ... z=0x1d，1=0x1e ... 0=0x27 */
static unsigned char usage_of(char ch)
{
    if (ch >= 'a' && ch <= 'z') return (unsigned char)(0x04 + ch - 'a');
    if (ch >= 'A' && ch <= 'Z') return (unsigned char)(0x04 + ch - 'A');
    if (ch >= '1' && ch <= '9') return (unsigned char)(0x1e + ch - '1');
    if (ch == '0') return 0x27;
    if (ch == ' ') return 0x2c;
    return 0;
}
static void type_keyboard(const char *s)
{
    for (const char *p = s; *p; p++) {
        unsigned char mod = 0;
        char c = *p;
        if (c >= 'A' && c <= 'Z') { mod = MOD_SHIFT; c = (char)(c - 'A' + 'a'); }
        tapmod(0, mod, usage_of(c));
    }
}

static void test_basic_typing(void)
{
    kbd_core_reset();
    clear_out();
    type_keyboard("hello world");
    expect("basic_typing", "hello world");
}

static void test_full_hid_table(void)
{
    /* 0x04..0x38 全表（不含 0x32 的 #/~ 已在表内） */
    static const char base[] =
        "abcdefghijklmnopqrstuvwxyz"
        "1234567890"
        "\n\x1b\x08\t "
        "-=[]\\#;'`,./";
    static const char shift[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        "!@#$%^&*()"
        "\n\x1b\x08\x1b[Z "
        "_+{}|~:\"~<>?";

    kbd_core_reset();
    clear_out();
    for (int u = 0x04; u <= 0x38; u++) {
        press1(0, 0, (unsigned char)u);
        release1(0, 0);
    }
    expect("hid_table_unshifted", base);

    kbd_core_reset();
    clear_out();
    for (int u = 0x04; u <= 0x38; u++) {
        press1(0, MOD_SHIFT, (unsigned char)u);
        rep(0, MOD_SHIFT, NULL);
        rep(0, 0, NULL);
    }
    expect("hid_table_shifted", shift);
}

static void test_capslock(void)
{
    kbd_core_reset();
    clear_out();
    tap(0, 0x39);                 /* Caps Lock 开 */
    tap(0, usage_of('a'));
    tapmod(0, MOD_SHIFT, usage_of('a'));
    tap(0, 0x39);                 /* Caps Lock 关 */
    tap(0, usage_of('a'));
    expect("capslock", "Aaa");
}

static void test_ctrl_combos(void)
{
    kbd_core_reset();
    clear_out();
    tapmod(0, MOD_CTRL, usage_of('c'));
    expect("ctrl_c", "\x03");

    clear_out();
    tapmod(0, MOD_CTRL, usage_of('a'));
    expect("ctrl_a", "\x01");

    clear_out();
    tapmod(0, MOD_CTRL | MOD_SHIFT, usage_of('c'));
    expect("ctrl_shift_c", "\x03");

    clear_out();
    tapmod(0, MOD_CTRL, 0x2f);    /* Ctrl+[ */
    expect("ctrl_bracket", "\x1b");

    /* Ctrl+数字仍保留原字符（与旧实现一致） */
    clear_out();
    tapmod(0, MOD_CTRL, usage_of('1'));
    expect("ctrl_digit", "1");
}

static void test_navigation(void)
{
    kbd_core_reset();
    clear_out();
    tap(0, 0x52);
    expect("up", "\x1b[A");

    clear_out();
    tap(0, 0x51);
    expect("down", "\x1b[B");

    clear_out();
    tap(0, 0x4f);
    expect("right", "\x1b[C");

    clear_out();
    tap(0, 0x50);
    expect("left", "\x1b[D");

    clear_out();
    tap(0, 0x4a);
    expect("home", "\x1b[H");

    clear_out();
    tap(0, 0x4d);
    expect("end", "\x1b[F");

    clear_out();
    tap(0, 0x4c);
    expect("delete", "\x1b[3~");

    clear_out();
    tap(0, 0x49);
    expect("insert", "\x1b[2~");

    clear_out();
    tap(0, 0x4b);
    expect("pgup", "\x1b[5~");

    clear_out();
    tap(0, 0x4e);
    expect("pgdn", "\x1b[6~");

    clear_out();
    tapmod(0, MOD_SHIFT, 0x50);
    expect("shift_left", "\x1b[1;2D");

    clear_out();
    tapmod(0, MOD_ALT, 0x4f);
    expect("alt_right", "\x1b[1;3C");

    clear_out();
    tapmod(0, MOD_CTRL, 0x52);
    expect("ctrl_up", "\x1b[1;5A");

    clear_out();
    tapmod(0, MOD_CTRL | MOD_SHIFT, 0x4c);
    expect("ctrl_shift_delete", "\x1b[3;6~");

    clear_out();
    tapmod(0, MOD_SHIFT, 0x2b);
    expect("shift_tab", "\x1b[Z");
}

static void test_hotkeys_and_fn(void)
{
    kbd_core_reset();
    clear_out();
    exit_n = shot_n = 0;

    press1(0, MOD_CTRL | MOD_SHIFT, 0x3a);  /* F1 */
    expect("hotkey_exit_no_char", "");
    release1(0, 0);
    if (exit_n != 1) { fail++; printf("FAIL hotkey_exit count=%d\n", exit_n); } else pass++;

    press1(0, 0, 0x45);                     /* F12 */
    expect("f12_no_char", "");
    release1(0, 0);
    if (shot_n != 1) { fail++; printf("FAIL hotkey_shot count=%d\n", shot_n); } else pass++;

    clear_out();
    tap(0, 0x3a);
    expect("f1_seq", "\x1bOP");

    clear_out();
    tap(0, 0x44);
    expect("f11_seq", "\x1b[23~");
}

static void test_keypad(void)
{
    kbd_core_reset();                 /* 默认 NumLock=开 */
    clear_out();
    tap(0, 0x59);                     /* KP1 */
    tap(0, 0x62);                     /* KP0 */
    tap(0, 0x63);                     /* KP. */
    tap(0, 0x57);                     /* KP+ */
    expect("keypad_num", "10.+");

    clear_out();
    tap(0, 0x53);                     /* NumLock 关 */
    tap(0, 0x59);                     /* KP1 -> End */
    tap(0, 0x5f);                     /* KP7 -> Home */
    expect("keypad_nav", "\x1b[F\x1b[H");

    clear_out();
    tapmod(0, MOD_SHIFT, 0x59);       /* NumLock 关 + Shift -> 数字 */
    expect("keypad_shift_digit", "1");

    clear_out();
    tap(0, 0x53);                     /* NumLock 开回来 */
    tap(0, 0x59);
    expect("keypad_num_again", "1");
}

static void test_repeat(void)
{
    kbd_core_reset();
    clear_out();
    kbd_core_tick(1000000);           /* now = 1.000s */
    press1(0, 0, usage_of('x'));
    expect("repeat_press", "x");

    kbd_core_tick(1499999);           /* 499.999ms 还不重复 */
    expect("repeat_before_delay", "x");

    kbd_core_tick(1500000);           /* 500ms 第一次重复 */
    expect("repeat_first", "xx");

    kbd_core_tick(1540000);
    expect("repeat_second", "xxx");

    kbd_core_tick(1580000);
    expect("repeat_third", "xxxx");

    release1(0, 0);
    kbd_core_tick(1800000);           /* 松开后不再重复 */
    expect("repeat_released", "xxxx");

    /* Shift 按住时的重复应保持大写 */
    kbd_core_reset();
    clear_out();
    kbd_core_tick(0);
    rep(0, MOD_SHIFT, NULL);
    press1(0, MOD_SHIFT, usage_of('a'));
    expect("repeat_shift_press", "A");
    kbd_core_tick(500000);
    expect("repeat_shift_repeat", "AA");
    release1(0, 0);

    /* Esc 不重复 */
    kbd_core_reset();
    clear_out();
    kbd_core_tick(0);
    press1(0, 0, 0x29);
    expect("esc_press", "\x1b");
    kbd_core_tick(900000);
    expect("esc_no_repeat", "\x1b");
    release1(0, 0);
}

static void test_multi_and_device(void)
{
    kbd_core_reset();
    clear_out();
    unsigned char two[6] = {usage_of('a'), usage_of('b'), 0, 0, 0, 0};
    rep(0, 0, two);
    expect("multi_key_report", "ab");
    rep(0, 0, NULL);

    /* 两个 HID 键盘设备互不干扰键状态 */
    kbd_core_reset();
    clear_out();
    press1(0, 0, usage_of('q'));
    release1(0, 0);
    press1(1, 0, usage_of('w'));
    release1(1, 0);
    expect("two_devices", "qw");
}

static void test_virtio(void)
{
    kbd_core_reset();
    clear_out();

    kbd_core_vin_key(42, 1);          /* LShift */
    kbd_core_vin_key(30, 1);          /* a */
    kbd_core_vin_key(30, 0);
    kbd_core_vin_key(42, 0);
    expect("vin_shift_a", "A");

    clear_out();
    kbd_core_vin_key(29, 1);          /* LCtrl */
    kbd_core_vin_key(46, 1);          /* c */
    kbd_core_vin_key(46, 0);
    kbd_core_vin_key(29, 0);
    expect("vin_ctrl_c", "\x03");

    clear_out();
    kbd_core_vin_key(105, 1);         /* Left */
    kbd_core_vin_key(105, 0);
    kbd_core_vin_key(111, 1);         /* Delete */
    kbd_core_vin_key(111, 0);
    expect("vin_nav", "\x1b[D\x1b[3~");

    clear_out();
    kbd_core_vin_key(58, 1);          /* CapsLock */
    kbd_core_vin_key(58, 0);
    kbd_core_vin_key(30, 1);
    kbd_core_vin_key(30, 0);
    expect("vin_caps", "A");

    clear_out();
    kbd_core_vin_key(58, 1);
    kbd_core_vin_key(58, 0);

    kbd_core_vin_key(69, 1);          /* NumLock 关 */
    kbd_core_vin_key(69, 0);
    kbd_core_vin_key(79, 1);          /* KP1 -> End */
    kbd_core_vin_key(79, 0);
    expect("vin_numlock", "\x1b[F");

    /* value=2（设备端重复）应忽略，不产生双字符 */
    clear_out();
    kbd_core_vin_key(69, 1); kbd_core_vin_key(69, 0);  /* NumLock 开回来 */
    kbd_core_vin_key(30, 1);
    kbd_core_vin_key(30, 2);
    kbd_core_vin_key(30, 2);
    kbd_core_vin_key(30, 0);
    expect("vin_ignore_value2", "a");
}

int main(void)
{
    test_basic_typing();
    test_full_hid_table();
    test_capslock();
    test_ctrl_combos();
    test_navigation();
    test_hotkeys_and_fn();
    test_keypad();
    test_repeat();
    test_multi_and_device();
    test_virtio();

    printf("keyboard_host: pass=%d fail=%d\n", pass, fail);
    return fail ? 1 : 0;
}
