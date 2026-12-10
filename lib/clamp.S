/*
 * libclamp.so —— 限幅算子（仅导出 clamp_op，无任何查询/重置接口）
 *
 * Linux x86-64 SysV ABI，纯位置无关汇编，不依赖 libc。
 *
 * double clamp_op(double x, double threshold)
 *   1) |x| <= threshold ：原样返回 x
 *   2) |x| >  threshold ：返回 +threshold / -threshold，
 *      并在本线程硬件 MXCSR 中持久置位 FTZ(bit6)+DAZ(bit15)。
 *      本库不提供任何关闭/查询该状态的接口——由调用方进程负责守卫。
 *
 * 注意：andpd/xorpd 的内存形式是 128 位操作数，要求 16 字节对齐，
 *       因此 .rodata 中的两个掩码均按 16 字节对齐并补齐为 16 字节。
 *
 * 注：入参合法性（threshold 为正的有限数）由网页服务在调用前校验。
 */

    .text
    .globl clamp_op
    .type clamp_op, @function
    .align 16
clamp_op:
    .cfi_startproc
    subq    $16, %rsp
    .cfi_def_cfa_offset 24

    movapd  %xmm0, %xmm2          /* xmm2 = 原始 x（先用于判负）  */
    andpd   .LC_abs(%rip), %xmm2  /* xmm2 = |x|（16B 对齐）       */
    ucomisd %xmm1, %xmm2          /* |x| 与 threshold 比较        */
    jbe     .Lwithin              /* |x| <= threshold 原样返回     */

    /* 越限：开本线程次正规刷零（FTZ + DAZ，粘滞，不恢复） */
    stmxcsr (%rsp)
    movl    (%rsp), %eax
    orl     $0x8040, %eax
    movl    %eax, 8(%rsp)
    ldmxcsr 8(%rsp)

    /* 结果取 ±threshold：在清零 xmm0 之前，先用原始 x 判负。
       ucomisd xmm2(=|x|), xmm0(=x)：x<0 时 CF=1 → 翻符号；
       x>=0 时 x==|x|（ZF=1）；NaN 时 PF=1，按负向兜底。 */
    ucomisd %xmm2, %xmm0
    jnb     .Lpositive            /* 非负（CF=0）取 +threshold     */
    xorpd   .LC_sign(%rip), %xmm1 /* 负向：翻转 threshold 符号     */
.Lpositive:
    movapd  %xmm1, %xmm0
    jmp     .Ldone

.Lwithin:
    /* |x| <= threshold：原样返回 x，不触碰 MXCSR */

.Ldone:
    addq    $16, %rsp
    .cfi_def_cfa_offset 8
    ret
    .cfi_endproc
    .size clamp_op, .-clamp_op

    .section .rodata
    .align 16
.LC_abs:                        /* 绝对值掩码（16B，16B 对齐） */
    .quad 0x7FFFFFFFFFFFFFFF
    .quad 0x7FFFFFFFFFFFFFFF
    .align 16
.LC_sign:                       /* 符号位掩码（16B，16B 对齐） */
    .quad 0x8000000000000000
    .quad 0x8000000000000000

    .section .note.GNU-stack,"",@progbits
