#!/bin/sh
# LoongOS 分层回归入口 —— 把「改完代码该跑什么」固化成一条命令
#
#   sh check.sh              # 全跑（L0→L4，约 40~60 分钟）
#   sh check.sh -l 0         # 只构建 + 三道守卫（1~2 分钟，每次改代码都该先跑这个）
#   sh check.sh -l 1         # L0 + 桌面交互核心（改 macdesktop/macwm/gfx 必跑）
#   sh check.sh -l 2         # 再加应用与系统能力
#   sh check.sh -l 3         # 再加重活（安装/网络/长稳）
#   sh check.sh -l 4         # 再加 ISO 构建与冒烟（发布前）
#   sh check.sh -o drag      # 只跑名字含 drag 的（配合 -l 使用）
#   sh check.sh -x           # 遇首个失败即停（默认继续，收集全貌）
#
# 设计原则：
#   1) 每项独立进程、独立超时、独立日志 —— 一个卡死不许拖垮整轮
#   2) 结论只看退出码，不看输出里的「PASS」字样 —— 避免串口假绿
#   3) 耗时与结果都落盘，便于和上一轮比「是不是变慢了」
#
# 日志：/tmp/loongos_check/<时间戳>/
set -u
cd "$(dirname "$0")" || exit 1

LEVEL=9
ONLY=""
FASTFAIL=0
while getopts "l:o:xh" opt; do
    case "$opt" in
        l) LEVEL="$OPTARG" ;;
        o) ONLY="$OPTARG" ;;
        x) FASTFAIL=1 ;;
        h) sed -n '2,25p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) exit 1 ;;
    esac
done

TS=$(date +%Y%m%d_%H%M%S)
LOGDIR="/tmp/loongos_check/$TS"
mkdir -p "$LOGDIR" || exit 1

# 层级|名称|命令|超时秒
MANIFEST="$LOGDIR/manifest.txt"
cat > "$MANIFEST" <<'EOF'
0|构建 + 三道守卫|sh build.sh|900
1|窗口交互 拖动/关闭/打开|python3 test_drag_close_open.py|480
1|桌面细致化 V|python3 test_desktop_v.py|600
1|窗口壳与焦点 U|python3 test_desktop_u.py|420
1|macwm 纯逻辑|python3 test_macdesktop.py|300
1|拖动渲染与残影|python3 test_drag_render.py|360
1|最小化动画|python3 test_minimize.py|300
1|开机桌面|python3 test_boot_desktop.py|300
2|App 内容 29 项|python3 test_desktop_apps.py|480
2|桌面交互 10 项|python3 test_desktop_interact.py|420
2|新 App 20 项|python3 test_desktop_newapps.py|480
2|双桌面应用互通|python3 test_desktop_bridge.py|480
2|星办公三件套骨架|python3 test_office.py|480
2|桌面性能基准|python3 test_perf_desktop.py|300
2|桌面体验补齐|python3 test_desk_extra.py|480
2|字库覆盖|python3 test_font_w.py|300
2|键盘输入到桌面|python3 test_kbd_desktop_w.py|300
2|键盘体验（双桌面行编辑）|python3 test_keyboard_ux.py|300
2|帧缓冲真实像素|python3 test_framebuffer.py|240
2|多分辨率显示|python3 test_resolution.py|480
2|inflate 纯逻辑解压（宿主）|python3 test_inflate.py|120
2|Safari 浏览器可用性|python3 test_browser.py|360
2|鼠标跟随|python3 test_mousemove.py|300
2|文件系统 stage4|python3 test_stage4_fs.py|300
2|EL0 用户程序|python3 test_stage5b_elf.py|300
3|行为黄金基线|python3 test_behavior.py --compare golden_behavior.txt|480
3|SMP 多核|python3 test_smp.py|300
3|资源在线验证|python3 test_resource_live.py|420
3|ARM 内核长稳|python3 test_stress_arm.py|600
3|NVMe 装盘|python3 test_nvme_install.py|600
3|安装器全链路|python3 test_install_disk.py|900
3|网卡 8 型号|python3 test_nic.py|600
3|SMB 客户端（需本机 samba+root，否则 SKIP）|python3 test_smb.py|420
4|ISO 构建|sh build_iso.sh|900
4|ISO 真机冒烟|python3 test_iso_boot.py|600
EOF

# 基线余量：跑之前记下来，跑完对比是否变紧
MARGIN0=""
[ -f bss_budget.txt ] && MARGIN0=$(sed -n 's/^margin_bytes=//p' bss_budget.txt | head -1)

N=0; PASS=0; FAIL=0; SKIP=0; STOP=0
FAILED_LIST=""

printf '########## LoongOS 分层回归  L<=%s  %s ##########\n' "$LEVEL" "$TS"
printf '%-4s %-3s %-26s %-8s %s\n' "序号" "层" "名称" "结果" "耗时"
printf -- '--------------------------------------------------------------\n'

while IFS='|' read -r lv name cmd tmo; do
    [ -z "$lv" ] && continue
    [ "$lv" -le "$LEVEL" ] || continue
    if [ -n "$ONLY" ]; then
        # 名称与命令都参与匹配：-o macdesktop 和 -o 纯逻辑 都能命中
        case "$name $cmd" in *"$ONLY"*) ;; *) continue ;; esac
    fi
    N=$((N + 1))
    script=$(echo "$cmd" | awk '{print $2}')
    if [ ! -f "$script" ]; then
        printf '%-4s %-3s %-26s %-8s %s\n' "$N" "$lv" "$name" "SKIP" "缺 $script"
        SKIP=$((SKIP + 1)); continue
    fi

    LOG="$LOGDIR/$(printf '%02d' "$N")_$(echo "$name" | tr ' /' '__').log"
    T0=$(date +%s)
    timeout "$tmo" $cmd > "$LOG" 2>&1
    rc=$?
    T1=$(date +%s); DT=$((T1 - T0))

    if [ $rc -eq 0 ]; then
        printf '%-4s %-3s %-26s %-8s %ss\n' "$N" "$lv" "$name" "PASS" "$DT"
        PASS=$((PASS + 1))
    else
        if [ $rc -eq 124 ]; then RES="TIMEOUT"; else RES="FAIL($rc)"; fi
        printf '%-4s %-3s %-26s %-8s %ss  %s\n' "$N" "$lv" "$name" "$RES" "$DT" "$LOG"
        FAIL=$((FAIL + 1)); FAILED_LIST="$FAILED_LIST\n  [$lv] $name  →  $LOG"
        if [ "$FASTFAIL" = 1 ]; then STOP=1; break; fi
    fi
done < "$MANIFEST"

printf -- '--------------------------------------------------------------\n'
printf '合计 %s 项：PASS=%s  FAIL=%s  SKIP=%s\n' "$N" "$PASS" "$FAIL" "$SKIP"
[ "$STOP" = 1 ] && printf '（-x 已启用，遇到首个失败停止）\n'

# 余量变化：变紧就是危险信号，哪怕测试全绿
if [ -f bss_budget.txt ]; then
    M1=$(sed -n 's/^margin_bytes=//p' bss_budget.txt | head -1)
    if [ -n "$MARGIN0" ] && [ -n "$M1" ] && [ "$MARGIN0" != "$M1" ]; then
        printf '内核上界余量：%s → %s B（%s）\n' "$MARGIN0" "$M1" \
            "$([ "$M1" -lt "$MARGIN0" ] && echo '变紧' || echo '变松')"
    elif [ -n "$M1" ]; then
        printf '内核上界余量：%s B\n' "$M1"
    fi
fi

if [ "$FAIL" -gt 0 ]; then
    printf '\n失败项：%b\n' "$FAILED_LIST"
    printf '\n排查顺序：先 tail 最后 40 行看是「判据断言失败」还是「起不来/超时」\n'
    printf '  - 断言失败 → 先确认是产品退化，还是测试写死了旧布局（Dock 项数/窗口下标）\n'
    printf '  - 起不来   → 先跑 -l 0 看守卫，再看串口日志有没有 panic / 页表异常\n'
fi
printf '\n日志目录：%s\n' "$LOGDIR"
[ "$FAIL" -eq 0 ]
