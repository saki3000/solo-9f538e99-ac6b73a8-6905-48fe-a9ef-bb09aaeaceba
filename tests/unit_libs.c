/*
 * unit_libs.c —— 两个 ELF 算子库的底层语义测试（不经过 HTTP 服务）
 *
 * 覆盖：
 *   1) 限幅：|x|<=阈值原样返回且 MXCSR 不被触碰
 *   2) 限幅：越限返回 ±阈值，且本线程 FTZ+DAZ 粘滞置位、不恢复
 *   3) 合算：标准态 base+k（k 个 2^-1024 累加 *2^1022）
 *   4) 合算：刷零态下脉冲全丢，结果退化为 base
 *   5) 线程隔离：一线程刷零不影响另一线程
 *
 * 用法: unit_libs /path/to/libclamp.so /path/to/libaccum.so
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef double (*clamp_fn)(double, double);
typedef double (*accum_fn)(double, int);

static unsigned rd_mxcsr(void) { unsigned v; __asm__ volatile ("stmxcsr %0":"=m"(v)); return v; }
static void wr_mxcsr(unsigned v) { __asm__ volatile ("ldmxcsr %0"::"m"(v)); }

static int failures = 0;
#define CHECK(cond, ...) do { \
    if (cond) { printf("  ok  %s\n", #cond); } \
    else { printf("  FAIL "); printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

static clamp_fn clamp_op;
static accum_fn accum_op;

static void *thread_ftz_worker(void *arg)
{
    (void)arg;
    wr_mxcsr(0x1F80);
    /* 越限限幅，打开本线程 FTZ */
    double r = clamp_op(100.0, 50.0);
    if (r != 50.0) return (void *)"clamp result wrong";
    if (!(rd_mxcsr() & 0x8040)) return (void *)"FTZ not set in worker";
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc != 3) { fprintf(stderr, "usage: %s libclamp.so libaccum.so\n", argv[0]); return 2; }
    void *hc = dlopen(argv[1], RTLD_NOW);
    void *ha = dlopen(argv[2], RTLD_NOW);
    if (!hc || !ha) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 2; }
    clamp_op = (clamp_fn)dlsym(hc, "clamp_op");
    accum_op = (accum_fn)dlsym(ha, "accum_op");
    if (!clamp_op || !accum_op) { fprintf(stderr, "dlsym failed\n"); return 2; }

    wr_mxcsr(0x1F80);

    printf("[1] 限幅：阈值内原样返回，MXCSR 不变\n");
    unsigned m0 = rd_mxcsr();
    CHECK(clamp_op(42.5, 50.0) == 42.5, "clamp(42.5,50)");
    CHECK(clamp_op(-50.0, 50.0) == -50.0, "边界 |x|==阈值 原样返回");
    CHECK(clamp_op(0.0, 50.0) == 0.0, "clamp(0,50)");
    CHECK(rd_mxcsr() == m0, "MXCSR 未被修改: 0x%04X", rd_mxcsr());

    printf("[2] 限幅：越限返回 ±阈值并打开 FTZ+DAZ，粘滞不恢复\n");
    CHECK(clamp_op(80.0, 50.0) == 50.0, "clamp(80,50)==50");
    CHECK((rd_mxcsr() & 0x8040) == 0x8040, "FTZ+DAZ 置位: 0x%04X", rd_mxcsr());
    unsigned m_ftz = rd_mxcsr();
    CHECK(clamp_op(10.0, 50.0) == 10.0, "刷零后阈值内仍正常返回值");
    CHECK(rd_mxcsr() == m_ftz, "状态粘滞不恢复: 0x%04X", rd_mxcsr());
    CHECK(clamp_op(-99.0, 7.0) == -7.0, "负向越限返回 -阈值");

    printf("[3] 合算：刷零态下 k 个脉冲全部丢失（结果回退为 base）\n");
    CHECK(accum_op(10.0, 0) == 10.0, "k=0 回基数");
    CHECK(accum_op(50.0, 4) == 50.0, "FTZ 下 accum(50,4)==50（4 脉冲全丢）");
    CHECK(accum_op(0.0, 64) == 0.0, "FTZ 下 k=64 仍为 0");

    printf("[4] 合算：恢复标准态后 base + k*0.25 精确成立\n");
    wr_mxcsr(0x1F80);
    CHECK(accum_op(50.0, 4) == 51.0, "标准态 accum(50,4)==51");
    CHECK(accum_op(51.0, 4) == 52.0, "标准态 accum(51,4)==52");
    CHECK(accum_op(10.0, 0) == 10.0, "标准态 accum(10,0)==10");
    CHECK(accum_op(10.0, 4) == 11.0, "标准态 accum(10,4)==11");
    CHECK(accum_op(0.0, 64) == 16.0, "标准态 accum(0,64)==16");
    CHECK(accum_op(-3.5, 1) == -3.25, "标准态 accum(-3.5,1)==-3.25");

    printf("[5] 线程隔离：子线程刷零不影响本线程标准态\n");
    wr_mxcsr(0x1F80);
    pthread_t th;
    void *tr = NULL;
    pthread_create(&th, NULL, thread_ftz_worker, NULL);
    pthread_join(th, &tr);
    CHECK(tr == NULL, "子线程内部断言: %s", tr ? (char *)tr : "ok");
    CHECK((rd_mxcsr() & 0x8040) == 0, "主线程 MXCSR 仍是标准态: 0x%04X", rd_mxcsr());
    CHECK(accum_op(0.0, 8) == 2.0, "主线程合算不受子线程刷零影响（8*0.25=2）");

    printf("\n%s（失败 %d 项）\n", failures ? "存在失败用例" : "全部通过", failures);
    return failures ? 1 : 0;
}
