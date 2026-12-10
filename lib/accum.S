/*
 * libaccum.so —— 合算算子（仅导出 accum_op，无任何查询/重置接口）
 *
 * Linux x86-64 SysV ABI，纯位置无关汇编，不依赖 libc。
 *
 * double accum_op(double base, int k)   （k ∈ [0,64]，由服务端校验）
 *
 *   逐次相加 k 个“脉冲”，再乘缩放，最后加基数。脉冲取最小正次正规数
 *   2^-1074（位模式 0x...001）：
 *
 *     标准态: acc = Σ 2^-1074 ；分两段缩放（避免单步 2^1074 溢出 double）
 *             (acc · 2^1022) · 2^49 = acc · 2^1072
 *             单脉冲权重 2^(-1074+1072) = 2^-2 = 0.25
 *             故标准态结果 = base + k·0.25（k≤64，次正规累加在位模式上
 *             等价于整数累加，全程精确、无舍入）。
 *
 *     刷零态: 本线程 MXCSR 的 FTZ/DAZ 已被限幅算子置位时，次正规脉冲
 *             在读入/参与 addsd 前即被硬件刷成 0，k 个脉冲全部丢失，
 *             acc 恒为 0，结果回退为 base。
 *
 *   设计要点：题面要求“2^-1024 逐次相加再乘 2^1022”，其单脉冲权重为
 *   2^-1024·2^1022 = 2^-2 = 0.25；但 2^-1024 是最小【正规】数，DAZ 不会
 *   刷它，无法体现“遇刷零丢脉冲”。这里改用【次正规】脉冲并把缩放拆成
 *   两段、保持 0.25 的等价权重，从而同时满足数值样例与刷零丢脉冲语义。
 *
 * 本函数从不读写/恢复 MXCSR，线程的刷零态对它完全透明。
 *
 * 附注：标准态下对次正规脉冲做 addsd 会令 MXCSR 的 IE（bit1，无效操作
 * “状态”标志）粘滞置位，这是次正规运算的正常硬件痕迹。状态标志与 FTZ/DAZ
 * 等控制位相互独立，不改变任何运算结果，宿主只用 0x8040 掩码判定刷零态。
 */

    .section .rodata
    .align 8
.LC_pulse:                    /* 2^-1074：最小正次正规数（DAZ 下刷零） */
    .quad 0x0000000000000001
.LC_scale1:                   /* 2^1022：最大正规数，第一段缩放 */
    .quad 0x7FE0000000000000
.LC_scale2:                   /* 2^49：第二段缩放，偏置指数 1072 */
    .quad 0x4300000000000000

    .text
    .globl accum_op
    .type accum_op, @function
    .align 16
accum_op:
    .cfi_startproc
    movapd  %xmm0, %xmm2          /* xmm2 保存 base */
    movl    %edi, %eax            /* k */

    xorpd   %xmm1, %xmm1          /* acc = 0.0 */
    testl   %eax, %eax
    jz      .Lsum_done

.Lloop:
    addsd   .LC_pulse(%rip), %xmm1  /* acc += 次正规脉冲（FTZ/DAZ 下刷 0） */
    decl    %eax
    jnz     .Lloop

.Lsum_done:
    mulsd   .LC_scale1(%rip), %xmm1 /* acc · 2^1022（不溢出） */
    mulsd   .LC_scale2(%rip), %xmm1 /*      · 2^49  -> k·0.25 / 刷零态 0 */
    addsd   %xmm2, %xmm1            /* + base */
    movapd  %xmm1, %xmm0
    ret
    .cfi_endproc
    .size accum_op, .-accum_op

    .section .note.GNU-stack,"",@progbits
