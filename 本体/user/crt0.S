/* 68.0-elf：LoongOS 用户态 C 运行库启动例程（crt0）
 * 内核进 EL0 时 SP_EL0=USER_END（16B 对齐）、ELR=_start、参数在主存固定区
 * UARGS_ADDR（见 user.h 的 u_argc/u_argv）。这里只负责调 main 并用其返回值
 * 发 SYS_exit，不依赖任何 libc / 动态链接器。 */
.text
.global _start
.type _start, %function
_start:
    bl main             /* x0 = main 的返回码 */
    mov x8, #1          /* SYS_exit */
    svc #0
1:  wfe                 /* 理论不可达：exit 不返回 */
    b 1b
.size _start, .-_start
.section .note.GNU-stack,"",%progbits
