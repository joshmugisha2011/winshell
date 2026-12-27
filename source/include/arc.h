/* ============================================================================
 * arc.h — 引用计数句柄的公开契约
 *
 * 所有权规则
 *   - 强句柄 hnd 维持对象存活；retain 与 release 必须严格配对；
 *   - 弱引用 wref 不维持存活，arc_weak_lock 返回新的强句柄或 NULL，
 *     绝不返回悬垂指针；
 *   - 对象的出边通过 scan 钩子声明，收集器据此找环；析构函数只释放
 *     非 ARC 资源，子对象由运行时释放。
 *
 * 线程模型与边界
 *   - 运行时对 retain/release/weak/collect 等生命周期操作线程安全：所有
 *     strong/weak 计数、对象状态迁移、注册表、墓碑与弱链表都在同一把递归
 *     临界区内读写，不混用锁外原子操作。
 *   - 对象 payload 不自动加锁：共享对象发布后不得被并发写，除非调用方自己
 *     同步。不可变 AST 可跨线程共享；shell 状态必须在创建线程之前克隆。
 *   - 句柄是裸指针。最后一次 release 之后不得再触碰该句柄（悬垂句柄属调用方
 *     UB）；墓碑表仅是最近的死亡地址诊断环，不是句柄表/代际 ID，也不保证
 *     捕获所有旧句柄。
 *   - 分配失败沿用受管分配器契约：溢出/OOM 打印错误并 ExitProcess(127)；
 *     所有分配函数不返回 NULL。
 *
 * 这些规则是内存安全的基础：违反它们不会立刻崩溃，但会在压力下变成
 * UAF 或泄漏，因此新增对象类型时必须同时提供 dtor 与 scan。
 * ==========================================================================*/
#ifndef ARC_H
#define ARC_H

#include <stdint.h>
#include <stddef.h>

#define ARC_MAGIC_LIVE 0x4C435241u /* 'ARCL' */
#define ARC_MAGIC_DEAD 0x44434552u /* 'RECD' */

typedef struct arc_hdr arc_hdr;
typedef arc_hdr *hnd; /* a strong handle */
typedef struct arc_weak wref;

typedef void (*arc_dtor_fn)(hnd self);
typedef void (*arc_visit_fn)(hnd child, void *ctx);
typedef void (*arc_scan_fn)(hnd self, arc_visit_fn visit, void *ctx);

enum {
    ARC_F_MARK = 1u << 0,  /* reachable from an external root (cycle GC) */
    ARC_F_DYING = 1u << 1, /* being torn down: refcount no longer honoured */
    ARC_F_GARBAGE = 1u << 2, /* cycle collector decided this object dies */
};

typedef enum {
    ARC_T_NONE = 0,
    ARC_T_SHELL,
    ARC_T_JOB,
    ARC_T_CMDLIST,
    ARC_T_ANDOR,
    ARC_T_PIPELINE,
    ARC_T_CMD,
    ARC_T_WORD,
    ARC_T_WSEG,
    ARC_T_REDIR,
    ARC_T_TOKEN,
    ARC_T_CASE,
    ARC_T_FILE,
    ARC_T_STR,
    ARC_T_ARRAY,
    ARC_T_FLAG,
    ARC_T_VAR,
    ARC_T_VAR_SAVED,
    ARC_T_FUNC,
    ARC_T_HASH,
    ARC_T_PROCSUB,
    ARC_T_COUNT
} arc_type;

struct arc_hdr {
    uint32_t magic;
    volatile int32_t strong;
    int32_t weak;
    int32_t gc_refs; /* refs coming from other live objects, per collection */
    uint16_t type;
    uint16_t flags;
    arc_dtor_fn dtor;
    arc_scan_fn scan;
    struct arc_hdr *prev;
    struct arc_hdr *next;
    struct arc_weak *weaks;
    size_t payload;
    const char *file; /* creation site, for leak reports */
    int line;
};

/* payload of a handle, as the concrete object type */
#define ARC_OBJ(T, h) ((T *)(h))
#define ARC_PAYLOAD(h) ((void *)((arc_hdr *)(h) + 1))

/* --- lifetime ------------------------------------------------------------ */
hnd arc_new(size_t payload, arc_type type, const char *file, int line);
void arc_hooks(hnd h, arc_dtor_fn dtor, arc_scan_fn scan);
hnd arc_retain_(hnd h, const char *file, int line);
void arc_release_(hnd h, const char *file, int line);

/* Allocate a T whose first member is an arc_hdr. The header is allocated by the
   runtime, so the payload is everything that follows it. */
#define arc_new_obj(T, kind) \
    ((T *)arc_new(sizeof(T) - sizeof(arc_hdr), (kind), __FILE__, __LINE__))
#define arc_retain(h) arc_retain_((hnd)(h), __FILE__, __LINE__)
#define arc_retain_as(T, h) ((T *)arc_retain_((hnd)(h), __FILE__, __LINE__))
#define arc_release(h) arc_release_((hnd)(h), __FILE__, __LINE__)

/* --- ARC strings, arrays and flags ---------------------------------------
 * 运行时的“拥有型指针”统一走 ARC：
 *   - arc_str 是不可变或原地追加的受管字符串，所有权在句柄上，不再手写
 *     xstrdup/xfree；
 *   - arc_array 持有 hnd 数组（元素强引用由 scan 钩子声明），数组扩容和
 *     释放都随对象生命周期完成；
 *   - arc_flag 是跨线程共享的原子标志（作业取消），替代裸 LONG*。
 * 借用的常量指针（const char *、strbuf/strvec 栈上视图）仍保持裸指针，
 * 它们不拥有内存，不属于对象图边。 */
typedef struct arc_str {
    arc_hdr h;
    size_t len;
    size_t cap;
    char *data;
} arc_str;

typedef struct arc_array {
    arc_hdr h;
    hnd *items;
    size_t count;
    size_t cap;
} arc_array;

typedef struct arc_flag {
    arc_hdr h;
    volatile int32_t value;
} arc_flag;

arc_str *astr_new(const char *s);
arc_str *astr_new_n(const char *s, size_t n);
arc_str *astr_steal(char *owned); /* adopts a ws_malloc/xstrdup buffer */
const char *astr_cstr(const arc_str *s); /* never NULL: "" for a NULL handle */
size_t astr_len(const arc_str *s);
void astr_set(arc_str **slot, const char *s);
void astr_set_n(arc_str **slot, const char *s, size_t n);
void astr_set_steal(arc_str **slot, char *owned);
void astr_append(arc_str **slot, const char *s, size_t n);

arc_array *arcarr_new(void);
/* 转移所有权：接管 item 已有的那一个强引用；push 后调用方不得再 release。 */
void arcarr_push_take(arc_array *v, hnd item);
/* 共享入列：内部先 retain 一份，调用方保留自己的强引用。 */
void arcarr_push_retain(arc_array *v, hnd item);
/* 清空数组；先摘下存储再逐个 release，允许数组包含自身。 */
void arcarr_clear(arc_array *v);
size_t arcarr_count(const arc_array *v);
hnd arcarr_get(const arc_array *v, size_t i); /* borrowed view */
hnd arcarr_take(arc_array *v, size_t i);      /* removes and returns owned */
arc_array *astrvec_new(void);
void astrvec_push(arc_array *v, const char *s);
void astrvec_clear(arc_array *v);
void astrvec_push_steal(arc_array *v, char *owned);
const char *astrvec_get(const arc_array *v, size_t i);
size_t astrvec_count(const arc_array *v);
void astrvec_remove(arc_array *v, size_t i);

arc_flag *aflag_new(int32_t initial);
int aflag_get(const arc_flag *f);
void aflag_set(arc_flag *f, int32_t value);
int aflag_exchange(arc_flag *f, int32_t value); /* returns the old value */

/* --- weak references ----------------------------------------------------- */
wref *arc_weak(hnd h);
hnd arc_weak_lock(wref *w); /* new strong handle, or NULL once dead */
void arc_weak_drop(wref *w); /* always safe, also after the target died */
int arc_weak_alive(wref *w);

/* --- cycle collection ---------------------------------------------------- */
/* 收集期间运行时持有全局 ARC 锁，阻止其他线程并发执行 retain/release/weak
   操作；但调用方仍必须保证对象 payload 图静止（没有线程在锁外改写字段），
   且后台作业已经结束。只在静止点（如退出前等待后台线程后）调用。 */
size_t arc_collect(void);

/* --- diagnostics --------------------------------------------------------- */
size_t arc_live_objects(void);
size_t arc_total_free(void);
size_t arc_bad_releases(void);
size_t arc_collected_cycles(void);
const char *arc_type_name(uint16_t type);
void arc_report(int verbose);

#endif /* ARC_H */
