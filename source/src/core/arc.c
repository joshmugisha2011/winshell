/* ============================================================================
 * arc.c — 引用计数运行时（ARC）：强引用、弱引用、环收集
 *
 * 线程模型（必须与实现保持一致）
 *   - ARC 运行时是“多线程安全”的：g_arc_cs 保护注册表、墓碑、strong/weak
 *     计数、magic/flags 状态迁移、弱引用链表以及所有全局诊断计数。retain、
 *     release、weak、weak_lock、weak_alive、weak_drop、collect 全部在这把
 *     递归临界区内读写计数；运行时内部不再混用 Interlocked 与普通读写。
 *   - 对象图（payload）本身不由 ARC 自动加锁：调用方必须保证共享对象在发布
 *     后不再被并发写，或者由调用方自己的锁保护。不可变 AST 可以跨管道段线程
 *     与后台作业共享；shell 状态在创建线程前由父线程克隆，线程只拿到自己的
 *     副本，避免父子线程同时读写同一变量表。
 *   - arc_collect() 在整个扫描/回收期间持有 g_arc_cs，因此并发的 ARC 生命周期
 *     操作会被阻塞到收集结束；但调用方仍必须保证没有线程在临界区之外直接
 *     改写对象 payload（例如正在执行的命令修改变量表），并且后台作业已静止。
 *     目前唯一调用点在退出时等待全部后台线程之后。
 *   - 句柄是裸指针：调用方在最后一次 release 之后不得再触碰该句柄，这是 API
 *     契约；墓碑表只是最近死亡地址的诊断环，不是句柄表/代际 ID，不能把
 *     “悬垂裸句柄”变成受支持用法。
 * ==========================================================================*/
#include "arc.h"
#include "ws.h"
#include <string.h>

/* One recursive lock protects every piece of ARC metadata: registry, tombstones,
 * strong/weak counters, magic/flags transitions, weak lists and diagnostics.
 * Every lifetime operation takes it, so no counter is ever read or written
 * outside the lock. CRITICAL_SECTION is recursive because dec_ref/destroy_one
 * callbacks may release children while the collector already holds the lock. */
static CRITICAL_SECTION g_arc_cs;
static INIT_ONCE g_arc_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK arc_init_once(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    InitializeCriticalSection(&g_arc_cs);
    return TRUE;
}

static void arc_lock(void) {
    InitOnceExecuteOnce(&g_arc_once, arc_init_once, NULL, NULL);
    EnterCriticalSection(&g_arc_cs);
}

static void arc_unlock(void) { LeaveCriticalSection(&g_arc_cs); }
static arc_hdr *g_live; /* registry of every live object */
static size_t g_live_count;
static size_t g_new_count;
static size_t g_free_count;
static size_t g_bad_release;
static size_t g_cycle_count;
static int g_collecting; /* protected by g_arc_cs */

static const char *const g_type_names[ARC_T_COUNT] = {
    "none", "shell", "job",    "cmdlist", "andor", "pipeline", "cmd",
    "word", "wseg",  "redir",  "token",   "case",  "file",
    "str",  "array", "flag", "var", "vsave", "func", "hash", "procsub",
};

const char *arc_type_name(uint16_t type) {
    return type < ARC_T_COUNT ? g_type_names[type] : "?";
}

/* 分配失败策略与受管分配器保持一致：ws_malloc/ws_realloc 不返回 NULL，溢出或
 * OOM 直接 ExitProcess(127)。ARC 在进入分配器前先做乘法/加法溢出检查，避免
 * 先回绕成小尺寸再踩穿堆；若未来需要可恢复的 OOM，必须整体改成返回 NULL
 * 的分配契约，而不是只让某几个 ARC 调用假装能返回 NULL。 */
static void arc_fatal_overflow(const char *what) {
    fprintf(stderr, "winshell: ARC %s size overflow\n", what);
    ExitProcess(127);
}

static size_t grow_cap(size_t cap, size_t need, size_t elem, size_t initial,
                       const char *what) {
    if (elem != 0 && need > SIZE_MAX / elem) arc_fatal_overflow(what);
    size_t out = cap ? cap : initial;
    while (out < need) {
        if (out > SIZE_MAX / 2) {
            out = need;
            break;
        }
        out *= 2;
    }
    if (elem != 0 && out > SIZE_MAX / elem) arc_fatal_overflow(what);
    return out;
}

/* ------------------------------------------------------------- tombstones */
/* 最近死亡地址的诊断环。句柄就是对象地址，因此真正的安全边界是调用方契约：
 * 最后一次 release 之后不得再使用该句柄。固定表溢出后旧地址会被遗忘，且
 * arc_new 复用地址时会清掉墓碑（地址复用后旧句柄本来就会与新对象混淆）。
 * 所以这里只做 best-effort 双释放诊断，绝不能被当作“裸句柄不会 UAF”的保证；
 * 要让旧句柄永远可检测，需要把公开接口改成句柄表/代际 ID，那会改变所有
 * obj->field 的访问方式，不属于当前裸指针 ARC 的设计范围。
 */
#define ARC_GRAVE_BUCKETS 512u
#define ARC_GRAVE_PER_BUCKET 16u

static arc_hdr *g_grave[ARC_GRAVE_BUCKETS][ARC_GRAVE_PER_BUCKET];
static unsigned char g_grave_pos[ARC_GRAVE_BUCKETS];

static unsigned grave_bucket(const void *p) {
    return (unsigned)(((uintptr_t)p >> 4) % ARC_GRAVE_BUCKETS);
}

/* caller holds g_arc_cs */
static int grave_has_locked(const void *p) {
    unsigned b = grave_bucket(p);
    for (unsigned i = 0; i < ARC_GRAVE_PER_BUCKET; i++)
        if (g_grave[b][i] == (arc_hdr *)p) return 1;
    return 0;
}

/* caller holds g_arc_cs */
static void grave_add_locked(arc_hdr *h) {
    unsigned b = grave_bucket(h);
    g_grave[b][g_grave_pos[b]++ % ARC_GRAVE_PER_BUCKET] = h;
}

/* caller holds g_arc_cs; a recycled address is alive again, so drop its old
   diagnostic tombstone rather than mistaking the fresh object for a dead one. */
static void grave_recycle_locked(arc_hdr *h) {
    unsigned b = grave_bucket(h);
    for (unsigned i = 0; i < ARC_GRAVE_PER_BUCKET; i++)
        if (g_grave[b][i] == h) g_grave[b][i] = NULL;
}

/* ---------------------------------------------------------------- registry */
/* caller holds g_arc_cs */
static void registry_add_locked(arc_hdr *h) {
    h->prev = NULL;
    h->next = g_live;
    if (g_live) g_live->prev = h;
    g_live = h;
    g_live_count++;
}

/* caller holds g_arc_cs */
static void registry_del_locked(arc_hdr *h) {
    if (h->prev) h->prev->next = h->next;
    else if (g_live == h) g_live = h->next;
    if (h->next) h->next->prev = h->prev;
    h->prev = h->next = NULL;
    if (g_live_count) g_live_count--;
}

/* 分配一个受管对象：头部 + payload 一次分配，返回头指针（也就是对象指针）。
 * 计数从 1 开始，调用方拿到即拥有一个强引用；注册进全局表以便泄漏报告，
 * 并记录创建位置（file:line）——泄漏时能直接指到 new 的那一行。
 * payload 为 0 也允许，用于纯标记对象。 */
hnd arc_new(size_t payload, arc_type type, const char *file, int line) {
    /* sizeof(arc_hdr) + payload 不能回绕：否则 ws_malloc 只拿到一个小块，
       后面的 memset 却按回绕前的长度写，直接踩穿堆。 */
    if (payload > SIZE_MAX - sizeof(arc_hdr)) arc_fatal_overflow("payload");
    arc_hdr *h = (arc_hdr *)ws_malloc(sizeof(arc_hdr) + payload, file, line);
    arc_lock();
    grave_recycle_locked(h);
    memset(h, 0, sizeof(arc_hdr) + payload);
    h->magic = ARC_MAGIC_LIVE;
    h->strong = 1;
    h->type = (uint16_t)type;
    h->payload = payload;
    h->file = file;
    h->line = line;
    registry_add_locked(h);
    g_new_count++;
    arc_unlock();
    return h;
}

/* 给对象挂析构与扫描钩子。必须在对象发布给其他模块之前调用，
 * 之后再改会让收集器看到不一致的图。
 */
void arc_hooks(hnd h, arc_dtor_fn dtor, arc_scan_fn scan) {
    if (!h) return;
    arc_lock();
    if (!grave_has_locked(h) && h->magic == ARC_MAGIC_LIVE &&
        !(h->flags & ARC_F_DYING)) {
        h->dtor = dtor;
        h->scan = scan;
    }
    arc_unlock();
}

/* ---------------------------------------------------- strings / arrays / flags */

static void astr_dtor(hnd self) {
    arc_str *s = (arc_str *)self;
    if (s->data) xfree(s->data);
    s->data = NULL;
    s->len = s->cap = 0;
}

arc_str *astr_new_n(const char *text, size_t n) {
    if (!text) return NULL;
    if (n == SIZE_MAX) arc_fatal_overflow("string");
    arc_str *s = arc_new_obj(arc_str, ARC_T_STR);
    arc_hooks((hnd)s, astr_dtor, NULL);
    s->data = (char *)xmalloc(n + 1);
    if (n) memcpy(s->data, text, n);
    s->data[n] = 0;
    s->len = n;
    s->cap = n + 1;
    return s;
}

arc_str *astr_new(const char *text) {
    return text ? astr_new_n(text, strlen(text)) : NULL;
}

arc_str *astr_steal(char *owned) {
    if (!owned) return NULL;
    arc_str *s = arc_new_obj(arc_str, ARC_T_STR);
    arc_hooks((hnd)s, astr_dtor, NULL);
    s->data = owned;
    s->len = strlen(owned);
    s->cap = s->len + 1;
    return s;
}

const char *astr_cstr(const arc_str *s) { return (s && s->data) ? s->data : ""; }
size_t astr_len(const arc_str *s) { return s ? s->len : 0; }

void astr_set_steal(arc_str **slot, char *owned) {
    if (!slot) {
        if (owned) xfree(owned);
        return;
    }
    arc_str *ns = astr_steal(owned);
    if (*slot) arc_release(*slot);
    *slot = ns;
}

void astr_set_n(arc_str **slot, const char *text, size_t n) {
    if (!slot) return;
    if (!text) {
        if (*slot) arc_release(*slot);
        *slot = NULL;
        return;
    }
    arc_str *ns = astr_new_n(text, n);
    if (*slot) arc_release(*slot);
    *slot = ns;
}

void astr_set(arc_str **slot, const char *text) {
    if (!text) {
        if (slot && *slot) {
            arc_release(*slot);
            *slot = NULL;
        }
        return;
    }
    astr_set_n(slot, text, strlen(text));
}

void astr_append(arc_str **slot, const char *s, size_t n) {
    if (!slot || !s) return;
    if (!*slot) *slot = astr_new("");
    arc_str *a = *slot;
    if (n == 0) return;
    /* s 可能指向正在被 realloc 的旧缓冲区：先记下偏移，扩容后修正。 */
    size_t off = (size_t)-1;
    uintptr_t base = (uintptr_t)a->data;
    uintptr_t addr = (uintptr_t)s;
    if (a->data && addr >= base && addr <= base + a->len)
        off = (size_t)(addr - base);
    if (n > SIZE_MAX - a->len - 1) arc_fatal_overflow("string append");
    size_t need = a->len + n + 1;
    if (need > a->cap) {
        size_t cap = grow_cap(a->cap, need, 1, 16, "string append");
        a->data = (char *)xrealloc(a->data, cap);
        a->cap = cap;
    }
    if (off != (size_t)-1) s = a->data + off;
    /* s 可以指向 a->data 内部，目标区域与源区域可能重叠，必须用 memmove。 */
    memmove(a->data + a->len, s, n);
    a->len += n;
    a->data[a->len] = 0;
}

static void arcarr_dtor(hnd self) {
    arc_array *a = (arc_array *)self;
    if (a->items) xfree(a->items);
    a->items = NULL;
    a->count = a->cap = 0;
}

static void arcarr_scan(hnd self, arc_visit_fn visit, void *ctx) {
    arc_array *a = (arc_array *)self;
    for (size_t i = 0; i < a->count; i++)
        if (a->items[i]) visit(a->items[i], ctx);
}

arc_array *arcarr_new(void) {
    arc_array *a = arc_new_obj(arc_array, ARC_T_ARRAY);
    arc_hooks((hnd)a, arcarr_dtor, arcarr_scan);
    return a;
}

/* 转移所有权：数组接管 item 已有的那一个强引用，调用方之后不得再 release。 */
void arcarr_push_take(arc_array *v, hnd item) {
    if (!v || !item) return;
    if (v->count == v->cap) {
        if (v->count == SIZE_MAX) arc_fatal_overflow("array");
        size_t cap = grow_cap(v->cap, v->count + 1, sizeof(*v->items), 4, "array");
        v->items = (hnd *)xrealloc(v->items, cap * sizeof(*v->items));
        v->cap = cap;
    }
    v->items[v->count++] = item;
}

/* 共享入列：数组自己 retain 一份，调用方保留原强引用（可继续使用/释放）。 */
void arcarr_push_retain(arc_array *v, hnd item) {
    if (!v || !item) return;
    hnd kept = arc_retain_(item, __FILE__, __LINE__);
    if (kept) arcarr_push_take(v, kept);
}

void arcarr_clear(arc_array *v) {
    if (!v) return;
    /* 先摘下存储并清零 count：若数组含自环，release 可能立刻销毁 v 并触发
       arcarr_dtor；如果循环继续读 v->count / v->items 就是 UAF。 */
    hnd *items = v->items;
    size_t count = v->count;
    v->items = NULL;
    v->count = v->cap = 0;
    for (size_t i = 0; i < count; i++)
        if (items[i]) arc_release(items[i]);
    if (items) xfree(items);
}

size_t arcarr_count(const arc_array *v) { return v ? v->count : 0; }
hnd arcarr_get(const arc_array *v, size_t i) {
    return (v && i < v->count) ? v->items[i] : NULL;
}

hnd arcarr_take(arc_array *v, size_t i) {
    if (!v || i >= v->count) return NULL;
    hnd h = v->items[i];
    if (i + 1 < v->count)
        memmove(&v->items[i], &v->items[i + 1], (v->count - i - 1) * sizeof(*v->items));
    v->count--;
    return h;
}

arc_array *astrvec_new(void) { return arcarr_new(); }
void astrvec_clear(arc_array *v) { arcarr_clear(v); }
void astrvec_push(arc_array *v, const char *s) {
    if (!v) return;
    arcarr_push_take(v, (hnd)astr_new(s ? s : ""));
}

void astrvec_push_steal(arc_array *v, char *owned) {
    if (!v) {
        if (owned) xfree(owned);
        return;
    }
    arc_str *s = astr_steal(owned);
    arcarr_push_take(v, (hnd)(s ? s : astr_new("")));
}

const char *astrvec_get(const arc_array *v, size_t i) {
    return astr_cstr((const arc_str *)arcarr_get(v, i));
}

size_t astrvec_count(const arc_array *v) { return arcarr_count(v); }

void astrvec_remove(arc_array *v, size_t i) {
    hnd h = arcarr_take(v, i);
    if (h) arc_release(h);
}

arc_flag *aflag_new(int32_t initial) {
    arc_flag *f = arc_new_obj(arc_flag, ARC_T_FLAG);
    arc_hooks((hnd)f, NULL, NULL); /* no children, no external resource */
    f->value = initial;
    return f;
}

int aflag_get(const arc_flag *f) {
    if (!f) return 0;
    return (int)InterlockedCompareExchange((volatile LONG *)&f->value, 0, 0);
}

void aflag_set(arc_flag *f, int32_t value) {
    if (f) InterlockedExchange((volatile LONG *)&f->value, (LONG)value);
}

int aflag_exchange(arc_flag *f, int32_t value) {
    if (!f) return 0;
    return (int)InterlockedExchange((volatile LONG *)&f->value, (LONG)value);
}

/* -------------------------------------------------------------------- weak */

struct arc_weak {
    arc_hdr *target;
    struct arc_weak *next;
    int alive;
};

/* caller holds g_arc_cs: the object is going away, every weak ref stops
   pointing at it immediately (so weak_alive turns false at strong==0 too) */
static void detach_weaks_locked(arc_hdr *h) {
    for (wref *w = h->weaks; w; w = w->next) {
        w->target = NULL;
        w->alive = 0;
    }
    h->weaks = NULL;
    h->weak = 0;
}

/* 为一个对象建立弱引用。弱引用登记在对象的弱链表里，对象销毁（或强计数
 * 归零进入待析构队列）时统一置空，因此 weak_lock 永远不会返回已释放的指针。
 */
wref *arc_weak(hnd h) {
    if (!h) return NULL;
    arc_lock();
    if (grave_has_locked(h) || h->magic != ARC_MAGIC_LIVE ||
        (h->flags & ARC_F_DYING) || h->strong <= 0) {
        arc_unlock();
        return NULL;
    }
    wref *w = (wref *)ws_calloc(1, sizeof(*w), __FILE__, __LINE__);
    if (!w) { /* ws_calloc is fatal on failure; defensive for custom allocators */
        arc_unlock();
        return NULL;
    }
    w->target = h;
    w->alive = 1;
    w->next = h->weaks;
    h->weaks = w;
    h->weak++;
    arc_unlock();
    return w;
}

/* 尝试把弱引用提升为强引用：对象仍存活则计数加一并返回句柄，否则返回
 * NULL。检查与加计数都在 g_arc_cs 内完成；dec_ref 的减计数同样在这把锁内，
 * 因此不会出现“检查通过后 strong 被减到 0、再被加回 1”的复活窗口。
 */
hnd arc_weak_lock(wref *w) {
    if (!w) return NULL;
    arc_lock();
    arc_hdr *t = w->target;
    hnd out = NULL;
    if (t && w->alive && !grave_has_locked(t) && t->magic == ARC_MAGIC_LIVE &&
        !(t->flags & ARC_F_DYING) && t->strong > 0 && t->strong < INT32_MAX) {
        t->strong++;
        out = t;
    }
    arc_unlock();
    return out;
}

/* 查询弱引用是否仍指向强存活的可用对象。strong 归零进入待析构队列的瞬间，
 * dec_ref 已在锁内置空弱引用，因此这里与 weak_lock 的判定保持一致。
 */
int arc_weak_alive(wref *w) {
    if (!w) return 0;
    arc_lock();
    arc_hdr *t = w->target;
    int alive = w->alive && t && t->magic == ARC_MAGIC_LIVE &&
                !(t->flags & ARC_F_DYING) && t->strong > 0;
    arc_unlock();
    return alive;
}

/* 释放弱引用本身（不是对象），从对象的弱链表里摘除并释放 wref。 */
void arc_weak_drop(wref *w) {
    if (!w) return;
    arc_lock();
    arc_hdr *t = w->target;
    if (t && w->alive) {
        wref **link = &t->weaks;
        int found = 0;
        while (*link) {
            if (*link == w) {
                *link = w->next;
                found = 1;
                break;
            }
            link = &(*link)->next;
        }
        if (found && t->weak > 0) t->weak--;
    }
    w->target = NULL;
    w->alive = 0;
    w->next = NULL;
    arc_unlock();
    ws_free(w, __FILE__, __LINE__);
}

/* ------------------------------------------------------------------- vector */
/* Small teardowns must not allocate, so the first N slots live on the stack. */
#define ARC_VEC_INLINE 16

typedef struct {
    arc_hdr *inl[ARC_VEC_INLINE];
    arc_hdr **items;
    size_t count;
    size_t cap;
} arc_vec;

static void vec_init(arc_vec *v) {
    v->items = v->inl;
    v->count = 0;
    v->cap = ARC_VEC_INLINE;
}

static void vec_push(arc_vec *v, arc_hdr *h) {
    if (v->count == v->cap) {
        if (v->count == SIZE_MAX) arc_fatal_overflow("vector");
        size_t cap = grow_cap(v->cap, v->count + 1, sizeof(arc_hdr *),
                              ARC_VEC_INLINE, "vector");
        arc_hdr **p;
        if (v->items == v->inl) {
            p = (arc_hdr **)ws_malloc(cap * sizeof(arc_hdr *), __FILE__, __LINE__);
            memcpy(p, v->inl, sizeof(v->inl));
        } else {
            p = (arc_hdr **)ws_realloc(v->items, cap * sizeof(arc_hdr *),
                                       __FILE__, __LINE__);
        }
        v->items = p;
        v->cap = cap;
    }
    v->items[v->count++] = h;
}

static void vec_free(arc_vec *v) {
    if (v->items && v->items != v->inl) ws_free(v->items, __FILE__, __LINE__);
    v->items = NULL;
    v->count = v->cap = 0;
}

/* --------------------------------------------------------------- teardown */

/* caller holds g_arc_cs */
static void bad_release_ptr_locked(const void *p, const char *file, int line) {
    g_bad_release++;
    fprintf(stderr, "winshell: arc: release/retain of dead handle %p at %s:%d\n", p,
            file ? file : "?", line);
}

/* caller holds g_arc_cs */
static void bad_release_locked(arc_hdr *h, const char *file, int line) {
    g_bad_release++;
    fprintf(stderr, "winshell: arc: release/retain of dead %s handle %s:%d at %s:%d\n",
            arc_type_name(h->type), h->file ? h->file : "?", h->line,
            file ? file : "?", line);
}

static void drain(arc_vec *pending);

/* 强计数减一。所有计数读写都在 g_arc_cs 内；归零时立刻置空弱引用并把对象
 * 推进 pending 队列，由 drain 迭代析构（避免长链递归爆栈）。计数已为 0 或
 * 对象处于 DYING 时再次 release 属于逻辑错误：记 bad release 并忽略，
 * 绝不把计数减成负数；持有 DYING 对象的回边只做不减到负数的记账。
 */
static void dec_ref(arc_hdr *h, arc_vec *pending, const char *file, int line) {
    if (!h) return;
    arc_lock();
    if (grave_has_locked(h)) { /* best-effort diagnostic: recent dead address */
        bad_release_ptr_locked(h, file, line);
        arc_unlock();
        return;
    }
    if (h->magic != ARC_MAGIC_LIVE) {
        bad_release_locked(h, file, line);
        arc_unlock();
        return;
    }
    if (h->flags & ARC_F_DYING) {
        if (h->strong > 0) h->strong--;
        arc_unlock();
        return;
    }
    if (h->strong <= 0) {
        bad_release_locked(h, file, line);
        arc_unlock();
        return;
    }
    h->strong--;
    if (h->strong == 0) {
        /* 归零即断开弱引用：weak_alive 与 weak_lock 从此刻起一致地判定死亡，
           不必等到 drain 稍后执行 destroy_one。 */
        detach_weaks_locked(h);
        vec_push(pending, h);
    }
    arc_unlock();
}

static void visit_dec(hnd child, void *ctx) {
    dec_ref((arc_hdr *)child, (arc_vec *)ctx, __FILE__, __LINE__);
}

/* 析构单个对象：先标记 DYING 并摘除弱引用，再扫描出边把子对象推进 pending，
 * 最后调用户 dtor 释放非 ARC 资源，再标记 DEAD/记墓碑/释放内存。
 * 计数与状态迁移都在锁内；scan/dtor 在锁外执行，避免用户代码长时间阻塞
 * 其他线程的 retain/release（arc_collect 自身已持有外层锁，递归临界区保证
 * 同一线程仍能进入这些路径）。
 */
static void destroy_one(arc_hdr *o, arc_vec *pending) {
    arc_lock();
    if (o->magic != ARC_MAGIC_LIVE) {
        arc_unlock();
        return;
    }
    o->flags |= ARC_F_DYING;
    registry_del_locked(o);
    detach_weaks_locked(o);
    arc_unlock();
    if (o->scan) o->scan(o, visit_dec, pending);
    if (o->dtor) o->dtor(o);
    arc_lock();
    o->magic = ARC_MAGIC_DEAD;
    o->strong = 0;
    o->dtor = NULL;
    o->scan = NULL;
    grave_add_locked(o);
    g_free_count++;
    arc_unlock();
    ws_free(o, __FILE__, __LINE__);
}

/* A plain index loop gives breadth-first teardown, so a 100k-long sibling
   chain cannot overflow the C stack the way a recursive release would. */
static void drain(arc_vec *pending) {
    for (size_t i = 0; i < pending->count; i++) {
        arc_hdr *o = pending->items[i];
        if (o->magic != ARC_MAGIC_LIVE) continue;
        destroy_one(o, pending);
    }
    vec_free(pending);
}

hnd arc_retain_(hnd h, const char *file, int line) {
    if (!h) return NULL;
    arc_lock();
    if (grave_has_locked(h) || h->magic != ARC_MAGIC_LIVE ||
        (h->flags & ARC_F_DYING) || h->strong <= 0 || h->strong == INT32_MAX) {
        /* never hand a dead handle back to the caller */
        bad_release_ptr_locked(h, file, line);
        arc_unlock();
        return NULL;
    }
    h->strong++;
    arc_unlock();
    return h;
}

void arc_release_(hnd h, const char *file, int line) {
    if (!h) return;
    arc_vec pending;
    vec_init(&pending);
    dec_ref(h, &pending, file, line);
    if (pending.count) drain(&pending);
}

/* ----------------------------------------------------------------- cycles */

static void visit_count(hnd child, void *ctx) {
    (void)ctx;
    arc_hdr *c = child;
    if (c && c->magic == ARC_MAGIC_LIVE && !(c->flags & ARC_F_DYING)) c->gc_refs++;
}

static void visit_mark(hnd child, void *ctx) {
    arc_hdr *c = child;
    arc_vec *stack = (arc_vec *)ctx;
    if (!c || c->magic != ARC_MAGIC_LIVE || (c->flags & ARC_F_DYING)) return;
    if (c->flags & ARC_F_MARK) return;
    c->flags |= ARC_F_MARK;
    vec_push(stack, c);
}

static void visit_release_live(hnd child, void *ctx) {
    arc_hdr *c = (arc_hdr *)child;
    if (!c || (c->flags & ARC_F_GARBAGE)) return;
    dec_ref(c, (arc_vec *)ctx, __FILE__, __LINE__);
}

/* 环收集：先对所有对象做一次“外部引用计数”统计（visit_count），
 * 计数为 0 的说明只被环内部引用，标记后统一回收。
 * 采用标记-清扫而非引用计数，是因为环无法靠计数归零发现。
 * 整个收集过程持有 g_arc_cs（递归锁，内部 dec_ref/destroy_one 可重入），
 * 因此并发线程的 ARC 生命周期操作会被串行化到收集结束；调用方仍需保证
 * 没有线程在锁外直接改写对象 payload 图，且后台作业已静止。
 * 返回回收的对象数，供诊断输出。
 */
size_t arc_collect(void) {
    arc_lock();
    if (g_collecting) {
        arc_unlock();
        return 0;
    }
    g_collecting = 1;

    arc_vec all, stack, garbage;
    vec_init(&all);
    vec_init(&stack);
    vec_init(&garbage);

    for (arc_hdr *h = g_live; h; h = h->next) vec_push(&all, h);

    for (size_t i = 0; i < all.count; i++) {
        all.items[i]->gc_refs = 0;
        all.items[i]->flags &= (uint16_t)~ARC_F_MARK;
    }
    for (size_t i = 0; i < all.count; i++) {
        arc_hdr *h = all.items[i];
        if (h->scan) h->scan(h, visit_count, NULL);
    }

    /* an object with more strong refs than internal edges has an outside owner */
    for (size_t i = 0; i < all.count; i++) {
        arc_hdr *h = all.items[i];
        if (h->strong > h->gc_refs && !(h->flags & ARC_F_MARK)) {
            h->flags |= ARC_F_MARK;
            vec_push(&stack, h);
        }
    }
    while (stack.count) {
        arc_hdr *h = stack.items[--stack.count];
        if (h->scan) h->scan(h, visit_mark, &stack);
    }

    for (size_t i = 0; i < all.count; i++)
        if (!(all.items[i]->flags & ARC_F_MARK)) vec_push(&garbage, all.items[i]);

    size_t freed = 0;
    if (garbage.count) {
        /* Mark every member before touching any edge. A plain visit_dec sweep
           would push cycle members with zeroed counts into drain(), free them,
           and then the loop below would dereference the freed headers. */
        for (size_t i = 0; i < garbage.count; i++)
            garbage.items[i]->flags |= ARC_F_DYING | ARC_F_GARBAGE;

        /* Release only edges that leave the cycle. Edges inside it die with the
           objects and must not be decremented individually. */
        arc_vec pending;
        vec_init(&pending);
        for (size_t i = 0; i < garbage.count; i++) {
            arc_hdr *g = garbage.items[i];
            if (g->scan) g->scan(g, visit_release_live, &pending);
        }
        if (pending.count) drain(&pending);

        /* No scan() here: their outgoing edges are either already released
           (live targets) or intentionally dropped with the cycle itself. */
        for (size_t i = 0; i < garbage.count; i++) {
            arc_hdr *g = garbage.items[i];
            if (g->magic != ARC_MAGIC_LIVE) continue;
            registry_del_locked(g);
            detach_weaks_locked(g);
            if (g->dtor) g->dtor(g);
            g->magic = ARC_MAGIC_DEAD;
            g->strong = 0;
            g->dtor = NULL;
            g->scan = NULL;
            grave_add_locked(g);
            ws_free(g, __FILE__, __LINE__);
            freed++;
        }
    }
    vec_free(&stack);
    vec_free(&garbage);
    vec_free(&all);

    g_cycle_count += freed;
    g_free_count += freed;
    g_collecting = 0;
    arc_unlock();
    return freed;
}

/* ------------------------------------------------------------ diagnostics */

size_t arc_live_objects(void) {
    arc_lock();
    size_t n = g_live_count;
    arc_unlock();
    return n;
}

size_t arc_total_free(void) {
    arc_lock();
    size_t n = g_free_count;
    arc_unlock();
    return n;
}

size_t arc_bad_releases(void) {
    arc_lock();
    size_t n = g_bad_release;
    arc_unlock();
    return n;
}

size_t arc_collected_cycles(void) {
    arc_lock();
    size_t n = g_cycle_count;
    arc_unlock();
    return n;
}

/* 打印诊断：活动对象数、按类型统计、坏释放次数；verbose 时逐条列出
 * 存活对象的类型与创建位置。只在调试与退出时调用。
 */
void arc_report(int verbose) {
    size_t per_type[ARC_T_COUNT];
    memset(per_type, 0, sizeof(per_type));
    /* A fixed snapshot of *values*, never of pointers: printing a header after
       the lock is dropped would be a use-after-free if the object died in
       between (the file/line strings are static, so copying them is enough). */
    struct {
        uint16_t type;
        int32_t strong;
        int32_t weak;
        const char *file;
        int line;
    } sample[40];
    size_t nsample = 0;
    arc_lock();
    for (arc_hdr *h = g_live; h; h = h->next) {
        if (h->type < ARC_T_COUNT) per_type[h->type]++;
        if (verbose && nsample < 40) {
            sample[nsample].type = h->type;
            sample[nsample].strong = h->strong;
            sample[nsample].weak = h->weak;
            sample[nsample].file = h->file;
            sample[nsample].line = h->line;
            nsample++;
        }
    }
    size_t total = g_live_count;
    size_t news = g_new_count;
    size_t freed = g_free_count;
    size_t bad = g_bad_release;
    size_t cyc = g_cycle_count;
    arc_unlock();

    if (verbose) {
        for (size_t i = 0; i < nsample; i++) {
            fprintf(stderr, "  live %-8s strong=%d weak=%d %s:%d\n",
                    arc_type_name(sample[i].type), (int)sample[i].strong,
                    (int)sample[i].weak, sample[i].file ? sample[i].file : "?",
                    sample[i].line);
        }
    }
    fprintf(stderr, "[winshell] arc: %zu live, %zu new, %zu freed, %zu bad, %zu cyclic\n", total,
            news, freed, bad, cyc);
    for (int t = 1; t < ARC_T_COUNT; t++)
        if (per_type[t]) fprintf(stderr, "  %-8s: %zu\n", arc_type_name((uint16_t)t), per_type[t]);
}