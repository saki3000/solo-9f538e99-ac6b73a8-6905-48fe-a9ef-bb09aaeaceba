/*
 * replayd.c —— 四线程算子作业回放服务
 *
 *   T0~T3 四条持久工作线程，各自 dlopen 两个只导出算子的 ELF 共享库
 *   （libclamp.so / libaccum.so）。线程硬件 MXCSR 状态在批内粘滞；
 *   库本身不提供查询/重置接口，复位与查询由宿主进程在自己的工作线程上完成。
 *
 * HTTP:
 *   GET  /            回放网页
 *   GET  /state       查询四条持久线程的刷零态
 *   POST /run         严格校验后执行 1~64 笔有序作业（新批次从标准态起跑）
 *   POST /recompute   守卫标准态，仅重跑最小集
 *
 * 资源自律：地址空间 64MiB、工作线程栈 64KiB、套接字收发超时 1 秒。
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define NTHREADS      4
#define MAXJOBS       64
#define MAX_BODY      (64 * 1024)
#define ARENA_SIZE    (256 * 1024)
#define STD_MXCSR     0x1F80u
#define FTZ_DAZ_BITS  0x8040u
#define OP_CLAMP      1
#define OP_ACCUM      2

/* ---------------- 算子签名 ---------------- */
typedef double (*clamp_fn)(double x, double threshold);
typedef double (*accum_fn)(double base, int k);

/* ---------------- 作业与结果 ---------------- */
typedef struct {
    int op;                 /* OP_CLAMP / OP_ACCUM */
    int thread;             /* 0..3 */
    double x, threshold;    /* clamp 入参 */
    int k;                  /* accum 的 k */
    int ref;                /* accum: -1 字面基数, >=0 引用前序作业号 */
    double base;            /* accum 基数（引用会在派发前解析成具体值） */
} Job;

typedef struct {
    int index, thread, op;
    double result;
    int entry_ftz, exit_ftz, opens_here, affected;
    int tamper_source;      /* -1 表示无 */
} JobResult;

/* ---------------- 工作线程信箱 ---------------- */
enum { M_NONE, M_RUN, M_GUARD, M_RESET, M_PROBE };

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    int mode, quit;
    Job job;
    double result;
    unsigned mxcsr_before, mxcsr_after;
} Worker;

static Worker workers[NTHREADS];
static clamp_fn g_clamp;
static accum_fn g_accum;

/* ---------------- 最近一批原态运行 ---------------- */
static Job       g_jobs[MAXJOBS];
static JobResult g_res[MAXJOBS];
static double    g_stdval[MAXJOBS];   /* 每笔作业的标准态数学值 */
static int       g_njobs, g_have_run;

/* ---------------- MXCSR 内联封装 ----------------
 * 0x8040 = FTZ(bit6) | DAZ(bit15)，仅这两位是本系统关心的“刷零控制位”。
 * 低 6 位是异常状态标志（如 IE/bit1 会因标准态下的次正规 addsd 粘滞置位），
 * 与控制位独立、不影响结果，判定刷零态时一律用掩码隔离，避免误读。 */
#define FTZ_MASK(v) ((v) & FTZ_DAZ_BITS)
static inline unsigned rd_mxcsr(void)
{
    unsigned v;
    __asm__ volatile ("stmxcsr %0" : "=m"(v));
    return v;
}
static inline void wr_mxcsr(unsigned v)
{
    __asm__ volatile ("ldmxcsr %0" : : "m"(v));
}

/* ---------------- 工作线程主循环 ---------------- */
static void *worker_main(void *arg)
{
    Worker *w = (Worker *)arg;
    wr_mxcsr(STD_MXCSR);                  /* 每条线程从标准态起跑 */

    for (;;) {
        pthread_mutex_lock(&w->mu);
        while (w->mode == M_NONE && !w->quit)
            pthread_cond_wait(&w->cv, &w->mu);
        if (w->quit) {
            pthread_mutex_unlock(&w->mu);
            return NULL;
        }
        int mode = w->mode;
        w->mxcsr_before = rd_mxcsr();

        if (mode == M_RESET) {
            /* 库无重置接口：宿主在自己的工作线程上复位硬件 MXCSR */
            wr_mxcsr(STD_MXCSR);
        } else if (mode == M_PROBE) {
            /* 库无查询接口：宿主在自己的工作线程上只读采样 */
        } else {
            /* M_RUN / M_GUARD 都先在标准态下调用算子；
               GUARD 在调用后恢复调用前的粘滞态 */
            if (mode == M_GUARD)
                wr_mxcsr(STD_MXCSR);

            if (w->job.op == OP_CLAMP)
                w->result = g_clamp(w->job.x, w->job.threshold);
            else
                w->result = g_accum(w->job.base, w->job.k);

            if (mode == M_GUARD)
                wr_mxcsr(w->mxcsr_before);
        }
        w->mxcsr_after = rd_mxcsr();
        w->mode = M_NONE;
        pthread_cond_signal(&w->cv);
        pthread_mutex_unlock(&w->mu);
    }
}

/* 同步向某条持久线程下发一条信箱指令 */
static void worker_send(int t, const Job *j, int mode)
{
    Worker *w = &workers[t];
    pthread_mutex_lock(&w->mu);
    if (j) w->job = *j;
    w->mode = mode;
    pthread_cond_signal(&w->cv);
    while (w->mode != M_NONE)
        pthread_cond_wait(&w->cv, &w->mu);
    pthread_mutex_unlock(&w->mu);
}

/* ---------------- 严格迷你 JSON 解析器（静态 arena） ---------------- */
enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ };
typedef struct JVal JVal;
typedef struct { char *key; JVal *val; } JMember;
struct JVal {
    int type;
    double num;
    int boolean;
    char *str;
    JVal **items; int n;
    JMember *mem; int nm;
};

typedef struct {
    const char *p, *end;
    char *arena;
    size_t used;
    int err;
    char errmsg[160];
} JParser;

static char j_arena[ARENA_SIZE];

static void jfail(JParser *ps, const char *fmt, ...)
{
    if (ps->err) return;
    ps->err = 1;
    va_list ap; va_start(ap, fmt);
    vsnprintf(ps->errmsg, sizeof(ps->errmsg), fmt, ap);
    va_end(ap);
}

static void *jalloc(JParser *ps, size_t n)
{
    n = (n + 15) & ~(size_t)15;
    if (ps->used + n > ARENA_SIZE) {
        jfail(ps, "JSON 结构过大（超出解析内存上限）");
        return NULL;
    }
    void *p = ps->arena + ps->used;
    ps->used += n;
    return p;
}
static void jskip_ws(JParser *ps)
{
    while (ps->p < ps->end &&
           (*ps->p == ' ' || *ps->p == '\t' || *ps->p == '\n' || *ps->p == '\r'))
        ps->p++;
}
static JVal *jparse_val(JParser *ps);

static char *jparse_str_raw(JParser *ps)
{
    if (ps->p >= ps->end || *ps->p != '"') { jfail(ps, "期望字符串"); return NULL; }
    const char *s = ++ps->p;
    while (ps->p < ps->end && *ps->p != '"') {
        if ((unsigned char)*ps->p < 0x20) { jfail(ps, "字符串含控制字符"); return NULL; }
        if (*ps->p == '\\') {
            if (++ps->p >= ps->end) { jfail(ps, "非法转义"); return NULL; }
            if (*ps->p == 'u') ps->p += 4;
        }
        ps->p++;
    }
    if (ps->p >= ps->end) { jfail(ps, "字符串未闭合"); return NULL; }
    const char *e = ps->p++;
    size_t cap = (size_t)(e - s) + 1;
    char *out = jalloc(ps, cap);
    if (!out) return NULL;
    char *o = out;
    const char *q = s;
    while (q < e) {
        if (*q != '\\') { *o++ = *q++; continue; }
        q++;
        switch (*q) {
        case '"': *o++ = '"'; break;
        case '\\': *o++ = '\\'; break;
        case '/': *o++ = '/'; break;
        case 'b': *o++ = '\b'; break;
        case 'f': *o++ = '\f'; break;
        case 'n': *o++ = '\n'; break;
        case 'r': *o++ = '\r'; break;
        case 't': *o++ = '\t'; break;
        case 'u': {
            if (e - q < 5) { jfail(ps, "非法 \\u 转义"); return NULL; }
            unsigned cp = 0;
            for (int i = 1; i <= 4; i++) {
                char c = q[i];
                cp <<= 4;
                if (c >= '0' && c <= '9') cp |= c - '0';
                else if (c >= 'a' && c <= 'f') cp |= c - 'a' + 10;
                else if (c >= 'A' && c <= 'F') cp |= c - 'A' + 10;
                else { jfail(ps, "非法 \\u 十六进制位"); return NULL; }
            }
            q += 4;
            if (cp >= 0xD800 && cp <= 0xDBFF && e - q >= 6 &&
                q[1] == '\\' && q[2] == 'u') {
                unsigned lo = 0;
                for (int i = 3; i <= 6; i++) {
                    char c = q[i];
                    lo <<= 4;
                    if (c >= '0' && c <= '9') lo |= c - '0';
                    else if (c >= 'a' && c <= 'f') lo |= c - 'a' + 10;
                    else if (c >= 'A' && c <= 'F') lo |= c - 'A' + 10;
                    else { jfail(ps, "非法代理对"); return NULL; }
                }
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                q += 6;
            } else if (cp >= 0xD800 && cp <= 0xDFFF) {
                jfail(ps, "孤立代理项"); return NULL;
            }
            if (cp < 0x80) *o++ = (char)cp;
            else if (cp < 0x800) {
                *o++ = (char)(0xC0 | (cp >> 6));
                *o++ = (char)(0x80 | (cp & 0x3F));
            } else if (cp < 0x10000) {
                *o++ = (char)(0xE0 | (cp >> 12));
                *o++ = (char)(0x80 | ((cp >> 6) & 0x3F));
                *o++ = (char)(0x80 | (cp & 0x3F));
            } else {
                *o++ = (char)(0xF0 | (cp >> 18));
                *o++ = (char)(0x80 | ((cp >> 12) & 0x3F));
                *o++ = (char)(0x80 | ((cp >> 6) & 0x3F));
                *o++ = (char)(0x80 | (cp & 0x3F));
            }
            break;
        }
        default: jfail(ps, "非法转义 \\%c", *q); return NULL;
        }
        q++;
    }
    *o = 0;
    return out;
}

static JVal *jparse_str(JParser *ps)
{
    char *s = jparse_str_raw(ps);
    if (!s) return NULL;
    JVal *v = jalloc(ps, sizeof(JVal));
    if (!v) return NULL;
    v->type = J_STR; v->str = s;
    return v;
}

static JVal *jparse_num(JParser *ps)
{
    const char *s = ps->p;
    if (*ps->p == '-') ps->p++;
    if (ps->p >= ps->end) { jfail(ps, "非法数字"); return NULL; }
    if (*ps->p == '0') ps->p++;
    else if (*ps->p >= '1' && *ps->p <= '9')
        while (ps->p < ps->end && isdigit((unsigned char)*ps->p)) ps->p++;
    else { jfail(ps, "非法数字"); return NULL; }
    if (ps->p < ps->end && *ps->p == '.') {
        ps->p++;
        if (ps->p >= ps->end || !isdigit((unsigned char)*ps->p))
            { jfail(ps, "非法小数"); return NULL; }
        while (ps->p < ps->end && isdigit((unsigned char)*ps->p)) ps->p++;
    }
    if (ps->p < ps->end && (*ps->p == 'e' || ps->p[0] == 'E')) {
        ps->p++;
        if (ps->p < ps->end && (*ps->p == '+' || *ps->p == '-')) ps->p++;
        if (ps->p >= ps->end || !isdigit((unsigned char)*ps->p))
            { jfail(ps, "非法指数"); return NULL; }
        while (ps->p < ps->end && isdigit((unsigned char)*ps->p)) ps->p++;
    }
    char buf[64];
    size_t len = (size_t)(ps->p - s);
    if (len >= sizeof(buf)) { jfail(ps, "数字过长"); return NULL; }
    memcpy(buf, s, len); buf[len] = 0;
    JVal *v = jalloc(ps, sizeof(JVal));
    if (!v) return NULL;
    v->type = J_NUM;
    v->num = strtod(buf, NULL);
    return v;
}

static int jlit(JParser *ps, const char *lit)
{
    size_t n = strlen(lit);
    if ((size_t)(ps->end - ps->p) < n || memcmp(ps->p, lit, n) != 0)
        { jfail(ps, "非法字面量"); return -1; }
    ps->p += n;
    return 0;
}

static JVal *jparse_arr(JParser *ps)
{
    ps->p++;
    JVal *v = jalloc(ps, sizeof(JVal));
    if (!v) return NULL;
    v->type = J_ARR; v->items = NULL; v->n = 0;
    jskip_ws(ps);
    if (ps->p < ps->end && *ps->p == ']') { ps->p++; return v; }
    JVal **tmp = NULL;
    int cap = 0;
    for (;;) {
        jskip_ws(ps);
        JVal *child = jparse_val(ps);
        if (ps->err) return NULL;
        if (v->n == cap) {
            cap = cap ? cap * 2 : 8;
            JVal **nt = jalloc(ps, sizeof(JVal *) * cap);
            if (!nt) return NULL;
            if (tmp) memcpy(nt, tmp, sizeof(JVal *) * v->n);
            tmp = nt;
        }
        tmp[v->n++] = child;
        jskip_ws(ps);
        if (ps->p >= ps->end) { jfail(ps, "数组未闭合"); return NULL; }
        if (*ps->p == ',') { ps->p++; continue; }
        if (*ps->p == ']') { ps->p++; break; }
        jfail(ps, "数组元素间应为 , 或 ]"); return NULL;
    }
    v->items = tmp;
    return v;
}

static JVal *jparse_obj(JParser *ps)
{
    ps->p++;
    JVal *v = jalloc(ps, sizeof(JVal));
    if (!v) return NULL;
    v->type = J_OBJ; v->mem = NULL; v->nm = 0;
    jskip_ws(ps);
    if (ps->p < ps->end && *ps->p == '}') { ps->p++; return v; }
    JMember *tmp = NULL;
    int cap = 0;
    for (;;) {
        jskip_ws(ps);
        char *key = jparse_str_raw(ps);
        if (ps->err) return NULL;
        for (int i = 0; i < v->nm; i++)
            if (strcmp(tmp[i].key, key) == 0)
                { jfail(ps, "重复键 %s", key); return NULL; }
        jskip_ws(ps);
        if (ps->p >= ps->end || *ps->p != ':') { jfail(ps, "期望 :"); return NULL; }
        ps->p++;
        jskip_ws(ps);
        JVal *child = jparse_val(ps);
        if (ps->err) return NULL;
        if (v->nm == cap) {
            cap = cap ? cap * 2 : 8;
            JMember *nt = jalloc(ps, sizeof(JMember) * cap);
            if (!nt) return NULL;
            if (tmp) memcpy(nt, tmp, sizeof(JMember) * v->nm);
            tmp = nt;
        }
        tmp[v->nm].key = key;
        tmp[v->nm].val = child;
        v->nm++;
        jskip_ws(ps);
        if (ps->p >= ps->end) { jfail(ps, "对象未闭合"); return NULL; }
        if (*ps->p == ',') { ps->p++; continue; }
        if (*ps->p == '}') { ps->p++; break; }
        jfail(ps, "对象成员间应为 , 或 }"); return NULL;
    }
    v->mem = tmp;
    return v;
}

static JVal *jparse_val(JParser *ps)
{
    jskip_ws(ps);
    if (ps->p >= ps->end) { jfail(ps, "空值"); return NULL; }
    char c = *ps->p;
    if (c == '"') return jparse_str(ps);
    if (c == '{') return jparse_obj(ps);
    if (c == '[') return jparse_arr(ps);
    if (c == '-' || (c >= '0' && c <= '9')) return jparse_num(ps);
    if (c == 't' || c == 'f') {
        int b = (c == 't');
        if (jlit(ps, b ? "true" : "false") < 0) return NULL;
        JVal *v = jalloc(ps, sizeof(JVal));
        if (!v) return NULL;
        v->type = J_BOOL; v->boolean = b;
        return v;
    }
    if (c == 'n') {
        if (jlit(ps, "null") < 0) return NULL;
        JVal *v = jalloc(ps, sizeof(JVal));
        if (!v) return NULL;
        v->type = J_NULL;
        return v;
    }
    jfail(ps, "非法 token 起始 '%c'", c);
    return NULL;
}

static JVal *json_parse(const char *buf, size_t n, char *err, size_t errcap)
{
    JParser ps;
    ps.p = buf; ps.end = buf + n;
    ps.arena = j_arena; ps.used = 0; ps.err = 0;
    JVal *root = jparse_val(&ps);
    if (ps.err) {
        snprintf(err, errcap, "%s", ps.errmsg);
        return NULL;
    }
    jskip_ws(&ps);
    if (ps.p != ps.end) {
        snprintf(err, errcap, "JSON 尾部存在多余字符");
        return NULL;
    }
    return root;
}
/* arena 为静态复用区，校验完成即不再需要解析树，无需释放 */
static void json_free(JVal *root) { (void)root; }

/* ---------------- 动态字符串 ---------------- */
typedef struct { char *d; size_t n, cap; } SB;
static void sb_grow(SB *b, size_t extra)
{
    if (b->n + extra + 1 <= b->cap) return;
    size_t nc = b->cap ? b->cap : 256;
    while (nc < b->n + extra + 1) nc *= 2;
    char *p = realloc(b->d, nc);
    if (!p) { perror("realloc"); _exit(2); }
    b->d = p; b->cap = nc;
}
static void sb_puts(SB *b, const char *s)
{
    size_t n = strlen(s);
    sb_grow(b, n);
    memcpy(b->d + b->n, s, n); b->n += n; b->d[b->n] = 0;
}
static void sb_printf(SB *b, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    va_list ap2; va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) { va_end(ap2); return; }
    sb_grow(b, (size_t)need);
    vsnprintf(b->d + b->n, b->cap - b->n, fmt, ap2);
    va_end(ap2);
    b->n += (size_t)need;
}
static void sb_num(SB *b, double v)
{
    char tmp[64];
    snprintf(tmp, sizeof(tmp), "%.17g", v);
    sb_puts(b, tmp);
}

/* ---------------- 作业校验与抽取 ---------------- */
static JVal *jget(JVal *obj, const char *key)
{
    if (!obj || obj->type != J_OBJ) return NULL;
    for (int i = 0; i < obj->nm; i++)
        if (strcmp(obj->mem[i].key, key) == 0)
            return obj->mem[i].val;
    return NULL;
}
static int jhas(JVal *obj, const char *key) { return jget(obj, key) != NULL; }

static int j_int(JVal *v, long *out)
{
    if (!v || v->type != J_NUM || !isfinite(v->num)) return 0;
    double d = v->num;
    if (d != floor(d) || d < -2147483648.0 || d > 2147483647.0) return 0;
    *out = (long)d;
    return 1;
}
static int j_finite_num(JVal *v, double *out)
{
    if (!v || v->type != J_NUM || !isfinite(v->num)) return 0;
    *out = v->num;
    return 1;
}

static int validate_jobs(JVal *root, Job *out, int *cnt, char *err, size_t ercap)
{
    JVal *arr = jget(root, "jobs");
    if (!arr || arr->type != J_ARR) {
        snprintf(err, ercap, "根对象必须包含 jobs 数组"); return 0;
    }
    if (arr->n < 1 || arr->n > MAXJOBS) {
        snprintf(err, ercap, "作业笔数必须在 1~64 之间（收到 %d）", arr->n);
        return 0;
    }
    if (root->nm != 1) { snprintf(err, ercap, "根对象只允许 jobs 字段"); return 0; }

    for (int i = 0; i < arr->n; i++) {
        JVal *jo = arr->items[i];
        char prefix[48];
        snprintf(prefix, sizeof(prefix), "第 %d 笔作业：", i);
        if (!jo || jo->type != J_OBJ)
            { snprintf(err, ercap, "%s必须是对象", prefix); return 0; }

        long t;
        if (!j_int(jget(jo, "thread"), &t) || t < 0 || t >= NTHREADS)
            { snprintf(err, ercap, "%sthread 必须是 0~3 的整数", prefix); return 0; }

        JVal *opv = jget(jo, "op");
        if (!opv || opv->type != J_STR)
            { snprintf(err, ercap, "%sop 必须是字符串 clamp/accum", prefix); return 0; }

        Job *j = &out[i];
        memset(j, 0, sizeof(*j));
        j->thread = (int)t;
        j->ref = -1;

        if (strcmp(opv->str, "clamp") == 0) {
            j->op = OP_CLAMP;
            if (jhas(jo, "k") || jhas(jo, "base") || jhas(jo, "ref"))
                { snprintf(err, ercap, "%sclamp 不接受 k/base/ref 参数", prefix); return 0; }
            double x, th;
            if (!j_finite_num(jget(jo, "x"), &x))
                { snprintf(err, ercap, "%sx 必须是有限数", prefix); return 0; }
            if (!j_finite_num(jget(jo, "threshold"), &th))
                { snprintf(err, ercap, "%sthreshold 必须是有限数", prefix); return 0; }
            if (!(th > 0.0))
                { snprintf(err, ercap, "%sthreshold 必须为正数", prefix); return 0; }
            if (jo->nm != 4)
                { snprintf(err, ercap, "%sclamp 仅允许 thread/op/x/threshold", prefix); return 0; }
            j->x = x; j->threshold = th;
        } else if (strcmp(opv->str, "accum") == 0) {
            j->op = OP_ACCUM;
            if (jhas(jo, "x") || jhas(jo, "threshold"))
                { snprintf(err, ercap, "%saccum 不接受 x/threshold 参数", prefix); return 0; }
            long k;
            if (!j_int(jget(jo, "k"), &k) || k < 0 || k > 64)
                { snprintf(err, ercap, "%sk 必须是 0~64 的整数", prefix); return 0; }
            j->k = (int)k;
            int has_base = jhas(jo, "base"), has_ref = jhas(jo, "ref");
            if (has_base && has_ref)
                { snprintf(err, ercap, "%sbase 与 ref 不能同时出现", prefix); return 0; }
            if (!has_base && !has_ref)
                { snprintf(err, ercap, "%saccum 必须提供 base 或 ref", prefix); return 0; }
            if (has_base) {
                double b;
                if (!j_finite_num(jget(jo, "base"), &b))
                    { snprintf(err, ercap, "%sbase 必须是有限数", prefix); return 0; }
                j->base = b;
            } else {
                long r;
                if (!j_int(jget(jo, "ref"), &r) || r < 0 || r >= i)
                    { snprintf(err, ercap, "%sref 必须引用此前已存在的作业号(0~%d)",
                               prefix, i - 1); return 0; }
                j->ref = (int)r;
            }
            if (jo->nm != 4)
                { snprintf(err, ercap, "%saccum 仅允许 thread/op/k/base|ref", prefix); return 0; }
        } else {
            snprintf(err, ercap, "%s未知算子 '%s'（仅支持 clamp/accum）",
                     prefix, opv->str);
            return 0;
        }
    }
    *cnt = arr->n;
    return 1;
}

/* ---------------- 标准态参考数学（纯 C，与库语义逐位一致） ---------------- */
static double std_clamp(double x, double th)
{
    double a = fabs(x);
    if (a <= th) return x;
    return x < 0 ? -th : th;
}
/* 单脉冲权重 0.25（= 2^-1024·2^1022 = 2^-2）；k≤64 且 0.25 为 2 的幂，
   k·0.25 在 double 下精确，与汇编两段缩放结果逐位一致。 */
static double std_accum(double base, int k)
{
    return base + (double)k * 0.25;
}

/* ---------------- HTTP 基础 ---------------- */
static char *g_index_html;
static size_t g_index_len;

static void http_send(int fd, int code, const char *ctype,
                      const char *body, size_t len)
{
    char hdr[512];
    int hn = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "Cache-Control: no-store\r\n"
        "\r\n",
        code, code == 200 ? "OK" :
              code == 400 ? "Bad Request" :
              code == 404 ? "Not Found" :
              code == 405 ? "Method Not Allowed" :
              code == 409 ? "Conflict" : "Internal Server Error",
        ctype, len);
    (void)write(fd, hdr, (size_t)hn);
    if (len) (void)write(fd, body, len);
}
static void http_json(int fd, int code, const char *body, size_t len)
{ http_send(fd, code, "application/json; charset=utf-8", body, len); }
static void http_error(int fd, int code, const char *msg)
{
    SB sb = {0};
    sb_puts(&sb, "{\"error\":\"");
    for (const char *p = msg; *p; p++) {
        if (*p == '"' || *p == '\\') sb_puts(&sb, "\\");
        char c[2] = {*p, 0};
        sb_puts(&sb, c);
    }
    sb_puts(&sb, "\"}");
    http_json(fd, code, sb.d, sb.n);
    free(sb.d);
}

/* ---------------- 原态执行 ---------------- */
static void handle_run(int fd, const char *body, size_t blen)
{
    char err[200];
    JVal *root = json_parse(body, blen, err, sizeof(err));
    if (!root) { http_error(fd, 400, err); return; }

    Job jobs[MAXJOBS];
    int n;
    if (!validate_jobs(root, jobs, &n, err, sizeof(err))) {
        json_free(root);
        http_error(fd, 400, err);
        return;
    }
    json_free(root);

    /* 四条持久线程统一复位：新批次从标准态起跑；
       复位之后批内不再重置，刷零态随线程粘滞 */
    for (int t = 0; t < NTHREADS; t++)
        worker_send(t, NULL, M_RESET);

    int ftz[NTHREADS] = {0, 0, 0, 0};
    int source[NTHREADS] = {-1, -1, -1, -1};

    SB sb = {0};
    sb_printf(&sb, "{\"batch\":%d,\"jobs\":[", n);

    for (int i = 0; i < n; i++) {
        Job *j = &jobs[i];
        int t = j->thread;
        int entry = ftz[t];

        /* 引用前序“实际结果”作为基数，派发到指定线程 */
        Job call = *j;
        if (j->op == OP_ACCUM && j->ref >= 0) {
            call.base = g_res[j->ref].result;
            call.ref = -1;
        }

        worker_send(t, &call, M_RUN);
        Worker *w = &workers[t];
        double result = w->result;
        int exit_ftz = (w->mxcsr_after & FTZ_DAZ_BITS) != 0;
        int opens = 0;
        if (j->op == OP_CLAMP && !entry && exit_ftz) {
            opens = 1;
            source[t] = i;
        }
        ftz[t] = exit_ftz ? 1 : 0;

        /* 标准态数学值（引用取前序标准值，用于差异判定与重算） */
        double sv;
        if (j->op == OP_CLAMP)
            sv = std_clamp(j->x, j->threshold);
        else {
            double b = j->ref >= 0 ? g_stdval[j->ref] : j->base;
            sv = std_accum(b, j->k);
        }
        g_stdval[i] = sv;

        int affected = (result != sv);
        /* 篡改源：开 FTZ 的限幅作业指向自身；被实改的作业按
           “直接硬件刷零”或“沿 ref 链溯源到上游篡改源”标注；未实改则为 null。 */
        int tamper = -1;
        if (opens)
            tamper = i;
        else if (affected) {
            if (entry)
                tamper = source[t];                 /* 同线程硬件刷零，源为开 FTZ 的限幅 */
            else if (j->ref >= 0)
                tamper = g_res[j->ref].tamper_source; /* 引用链传递，溯源到最初限幅 */
        }

        g_jobs[i] = *j;
        g_res[i] = (JobResult){
            .index = i, .thread = t, .op = j->op, .result = result,
            .entry_ftz = entry, .exit_ftz = exit_ftz,
            .opens_here = opens, .affected = affected,
            .tamper_source = tamper
        };

        if (i) sb_puts(&sb, ",");
        sb_printf(&sb, "{\"index\":%d,\"thread\":%d,\"op\":\"%s\",\"input\":{",
                  i, t, j->op == OP_CLAMP ? "clamp" : "accum");
        if (j->op == OP_CLAMP) {
            sb_puts(&sb, "\"x\":");
            sb_num(&sb, j->x);
            sb_puts(&sb, ",\"threshold\":");
            sb_num(&sb, j->threshold);
        } else {
            sb_printf(&sb, "\"k\":%d,", j->k);
            if (j->ref >= 0)
                sb_printf(&sb, "\"ref\":%d", j->ref);
            else {
                sb_puts(&sb, "\"base\":");
                sb_num(&sb, j->base);
            }
        }
        sb_puts(&sb, "},\"result\":");
        sb_num(&sb, result);
        sb_printf(&sb,
            ",\"entryFtz\":%s,\"exitFtz\":%s,\"opensFtz\":%s,"
            "\"resultAffected\":%s,\"tamperSource\":",
            entry ? "true" : "false",
            exit_ftz ? "true" : "false",
            opens ? "true" : "false",
            affected ? "true" : "false");
        if (tamper >= 0) sb_printf(&sb, "%d}", tamper);
        else sb_puts(&sb, "null}");
    }
    sb_puts(&sb, "],\"threads\":[");
    for (int t = 0; t < NTHREADS; t++) {
        if (t) sb_puts(&sb, ",");
        sb_printf(&sb, "{\"thread\":%d,\"ftz\":%s,\"openedBy\":",
                  t, ftz[t] ? "true" : "false");
        if (source[t] >= 0) sb_printf(&sb, "%d}", source[t]);
        else sb_puts(&sb, "null}");
    }
    sb_puts(&sb, "],\"note\":\"新批次从标准态起跑；刷零态批内粘滞不重置；"
                  "库无查询/重置接口，复位与采样均由宿主在工作线程内完成\"}");

    g_njobs = n;
    g_have_run = 1;
    http_json(fd, 200, sb.d, sb.n);
    free(sb.d);
}

/* ---------------- 定向重算（守卫标准态 + 最小集） ---------------- */
static int is_in(const int *a, int n, int v)
{
    for (int i = 0; i < n; i++)
        if (a[i] == v) return 1;
    return 0;
}

static void handle_recompute(int fd)
{
    if (!g_have_run) {
        http_error(fd, 409, "尚无原态批次，请先 POST /run");
        return;
    }
    int n = g_njobs;
    int changed[MAXJOBS], rerun[MAXJOBS], skipped[MAXJOBS];
    int nc = 0, nr = 0, ns = 0;
    double newval[MAXJOBS];
    int action[MAXJOBS];      /* 1=重跑 0=跳过 */

    /* 先求每笔作业在标准态下的新值；同时记录“上游值实改”集合。
       上游实改判定：引用到的上游作业，其【原态实际结果】与重算新值不同
       （不能与标准值比——原态被污染时实际结果本就偏离标准值）。 */
    for (int i = 0; i < n; i++) {
        Job *j = &g_jobs[i];
        int ch = 0;
        if (j->op == OP_ACCUM && j->ref >= 0) {
            int r = j->ref;
            if (newval[r] != g_res[r].result) ch = 1;
        }
        if (ch) changed[nc++] = i;

        if (j->op == OP_CLAMP)
            newval[i] = std_clamp(j->x, j->threshold);
        else {
            double b = j->ref >= 0 ? newval[j->ref] : j->base;
            newval[i] = std_accum(b, j->k);
        }
        action[i] = 0;
    }

    /* 最小集 = 原态进场刷零已开 ∪ 上游值实改；
       每笔都在其原线程上以守卫方式调用：进场标准态、离场恢复粘滞态 */
    int guard_ok = 1;
    for (int i = 0; i < n; i++) {
        JobResult *r = &g_res[i];
        if (!r->entry_ftz && !is_in(changed, nc, i)) {
            skipped[ns++] = i;
            continue;
        }
        Job call = g_jobs[i];
        if (call.op == OP_ACCUM && call.ref >= 0) {
            call.base = newval[call.ref];
            call.ref = -1;
        }
        worker_send(r->thread, &call, M_GUARD);
        Worker *w = &workers[r->thread];
        if (w->mxcsr_before != w->mxcsr_after)
            guard_ok = 0;                       /* 守卫失败：粘滞态被扰动 */
        if (w->result != newval[i])
            guard_ok = 0;                       /* 守卫结果必须等于标准数学值 */
        rerun[nr++] = i;
        action[i] = 1;
    }

    SB sb = {0};
    sb_puts(&sb, "{\"guard\":\"enter-standard-mxcsr-and-restore-on-exit\",");
    sb_printf(&sb, "\"threadStatePreserved\":%s,", guard_ok ? "true" : "false");
    sb_puts(&sb, "\"changed\":[");
    for (int i = 0; i < nc; i++) { if (i) sb_puts(&sb, ","); sb_printf(&sb, "%d", changed[i]); }
    sb_puts(&sb, "],\"rerun\":[");
    for (int i = 0; i < nr; i++) { if (i) sb_puts(&sb, ","); sb_printf(&sb, "%d", rerun[i]); }
    sb_puts(&sb, "],\"skipped\":[");
    for (int i = 0; i < ns; i++) { if (i) sb_puts(&sb, ","); sb_printf(&sb, "%d", skipped[i]); }
    sb_puts(&sb, "],\"jobs\":[");
    for (int i = 0; i < n; i++) {
        JobResult *r = &g_res[i];
        double result = action[i] ? newval[i] : r->result;
        if (i) sb_puts(&sb, ",");
        sb_printf(&sb,
            "{\"index\":%d,\"thread\":%d,\"op\":\"%s\",\"action\":\"%s\","
            "\"original\":",
            i, r->thread,
            r->op == OP_CLAMP ? "clamp" : "accum",
            action[i] ? "rerun" : "skipped");
        sb_num(&sb, r->result);
        sb_puts(&sb, ",\"result\":");
        sb_num(&sb, result);
        sb_printf(&sb, ",\"resultChanged\":%s}",
                  (result != r->result) ? "true" : "false");
    }
    sb_puts(&sb, "]}");
    http_json(fd, guard_ok ? 200 : 500, sb.d, sb.n);
    free(sb.d);
}

/* ---------------- /state ---------------- */
static void handle_state(int fd)
{
    SB sb = {0};
    sb_puts(&sb, "{\"threads\":[");
    for (int t = 0; t < NTHREADS; t++) {
        worker_send(t, NULL, M_PROBE);          /* 让工作线程自报 MXCSR */
        unsigned m = workers[t].mxcsr_after;
        if (t) sb_puts(&sb, ",");
        sb_printf(&sb,
            "{\"thread\":%d,\"ftz\":%s,\"mxcsr\":\"0x%04X\"}",
            t, (m & FTZ_DAZ_BITS) ? "true" : "false", m);
    }
    sb_printf(&sb, "],\"haveBatch\":%s}", g_have_run ? "true" : "false");
    http_json(fd, 200, sb.d, sb.n);
    free(sb.d);
}

/* ---------------- 连接处理 ---------------- */
/* 优雅收尾：先发 FIN（SHUT_WR），再排空客户端可能仍在发送的字节，
   最后 close。避免“客户端还在写、服务端已 close”导致的 TCP RST。 */
static void graceful_close(int fd)
{
    char drain[1024];
    if (shutdown(fd, SHUT_WR) == 0) {
        for (;;) {
            ssize_t n = read(fd, drain, sizeof(drain));
            if (n <= 0) break;
        }
    }
    close(fd);
}

static void handle_conn(int fd)
{
    struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char *buf = malloc(MAX_BODY + 1);
    if (!buf) { http_error(fd, 500, "内存不足"); graceful_close(fd); return; }
    size_t total = 0;
    ssize_t r;
    size_t header_end = (size_t)-1;
    while (header_end == (size_t)-1 && total < MAX_BODY) {
        r = read(fd, buf + total, MAX_BODY - total);
        if (r <= 0) break;
        total += (size_t)r;
        buf[total] = 0;
        char *p = strstr(buf, "\r\n\r\n");
        if (p) header_end = (size_t)(p - buf);
    }
    if (header_end == (size_t)-1) {
        http_error(fd, 400, "请求头不完整或超过 64KiB");
        free(buf); graceful_close(fd); return;
    }
    buf[header_end] = 0;

    char method[16], path[256], proto[16];
    if (sscanf(buf, "%15s %255s %15s", method, path, proto) != 3) {
        http_error(fd, 400, "请求行非法");
        free(buf); graceful_close(fd); return;
    }

    long content_length = 0;
    char *h = buf;
    while ((h = strstr(h, "\r\n")) != NULL) {
        h += 2;
        if (strncasecmp(h, "content-length:", 15) == 0) {
            const char *v = h + 15;
            while (*v == ' ' || *v == '\t') v++;
            content_length = strtol(v, NULL, 10);
        }
    }
    if (content_length < 0 || content_length > MAX_BODY) {
        http_error(fd, 400, "请求体超过 64KiB 上限");
        free(buf); graceful_close(fd); return;
    }

    size_t body_start = header_end + 4;
    while (total < body_start + (size_t)content_length) {
        r = read(fd, buf + total, MAX_BODY - total);
        if (r <= 0) break;
        total += (size_t)r;
    }
    const char *body = buf + body_start;
    size_t blen = total - body_start;
    if (blen < (size_t)content_length) {
        http_error(fd, 400, "请求体接收不完整（1 秒超时）");
        free(buf); graceful_close(fd); return;
    }

    if (strcmp(method, "GET") == 0 &&
        (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0)) {
        http_send(fd, 200, "text/html; charset=utf-8",
                  g_index_html, g_index_len);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/state") == 0) {
        handle_state(fd);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/run") == 0) {
        handle_run(fd, body, blen);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/recompute") == 0) {
        handle_recompute(fd);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/healthz") == 0) {
        http_json(fd, 200, "{\"status\":\"ok\"}", 15);
    } else {
        http_error(fd,
                   (strcmp(method, "GET") == 0 || strcmp(method, "POST") == 0)
                       ? 404 : 405,
                   "仅支持 GET /、GET /state、POST /run、POST /recompute");
    }
    free(buf);
    graceful_close(fd);
}

/* ---------------- 启动 ---------------- */
static void *load_lib(const char *dir, const char *name)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (h) return h;
    return dlopen(name, RTLD_NOW | RTLD_LOCAL);
}

static char *read_file_all(const char *path, size_t *len)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size > 4 * 1024 * 1024) { close(fd); return NULL; }
    char *p = malloc((size_t)st.st_size + 1);
    if (!p) { close(fd); return NULL; }
    size_t off = 0;
    while (off < (size_t)st.st_size) {
        ssize_t rr = read(fd, p + off, (size_t)st.st_size - off);
        if (rr <= 0) break;
        off += (size_t)rr;
    }
    close(fd);
    p[off] = 0;
    if (len) *len = off;
    return p;
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);

    /* 64MiB 地址空间自律（受硬限额约束时尽力而为） */
    struct rlimit rl;
    if (getrlimit(RLIMIT_AS, &rl) == 0) {
        rlim_t want = 64 * 1024 * 1024;
        rlim_t target = want;
        if (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < target)
            target = rl.rlim_max;
        if (rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur > target) {
            rl.rlim_cur = target;
            setrlimit(RLIMIT_AS, &rl);
        }
    }

    const char *libdir = getenv("LIBDIR");
    if (!libdir) libdir = "./build";
    void *hc = load_lib(libdir, "libclamp.so");
    void *ha = load_lib(libdir, "libaccum.so");
    if (!hc || !ha) {
        fprintf(stderr, "dlopen 失败: %s\n", dlerror());
        return 1;
    }
    g_clamp = (clamp_fn)(uintptr_t)dlsym(hc, "clamp_op");
    g_accum = (accum_fn)(uintptr_t)dlsym(ha, "accum_op");
    if (!g_clamp || !g_accum) {
        fprintf(stderr, "dlsym 失败\n");
        return 1;
    }

    const char *htmlpath = getenv("HTML_PATH");
    if (!htmlpath) htmlpath = "./web/index.html";
    g_index_html = read_file_all(htmlpath, &g_index_len);
    if (!g_index_html)
        g_index_html = read_file_all("/app/web/index.html", &g_index_len);
    if (!g_index_html) {
        static const char fallback[] =
            "<!doctype html><meta charset=utf-8><title>replay</title>"
            "<p>index.html 缺失，请通过 API 访问。</p>";
        g_index_html = strdup(fallback);
        g_index_len = sizeof(fallback) - 1;
    }

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64 * 1024);
    pthread_t th[NTHREADS];
    for (int t = 0; t < NTHREADS; t++) {
        pthread_mutex_init(&workers[t].mu, NULL);
        pthread_cond_init(&workers[t].cv, NULL);
        if (pthread_create(&th[t], &attr, worker_main, &workers[t]) != 0) {
            perror("pthread_create");
            return 1;
        }
    }
    pthread_attr_destroy(&attr);

    int port = 8080;
    const char *pe = getenv("PORT");
    if (pe) { long p = strtol(pe, NULL, 10); if (p > 0 && p < 65536) port = (int)p; }

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_port = htons((unsigned short)port)
    };
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind"); return 1;
    }
    if (listen(srv, 16) < 0) { perror("listen"); return 1; }
    fprintf(stderr, "replayd listening on :%d (threads=%d, AS cap=64MiB)\n",
            port, NTHREADS);

    for (;;) {
        int cfd = accept(srv, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            continue;
        }
        handle_conn(cfd);
    }
}
