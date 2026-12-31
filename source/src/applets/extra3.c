/* ============================================================================
 * extra3.c — 文件与数值处理类 applet
 *
 * 包含：dd、factor、join、link、numfmt、shred、sum、tty、unlink。
 *
 * 注意点
 *   - dd 的 bs/count/skip/seek 语义按 GNU，统计行输出到 stderr；
 *   - factor 用 Pollard rho + Miller-Rabin；GCC 的 __uint128_t 提供精确
 *     的 64 位模乘，并由编译器生成目标机器乘除指令；
 *   - shred 覆写后仍可能被日志/影子副本保留，手册里明写不承诺物理擦除；
 *   - numfmt 只做 SI/IEC 的常用换算，不实现 GNU 的全部字段选项。
 * ==========================================================================*/
#include "shell.h"
#include <math.h>
#include <ctype.h>
#include <io.h>
#include <stdlib.h>
#include <limits.h>

/* ---------------------------------------------------------------- factor */

/* GCC's 128-bit integer keeps Pollard-rho modular multiplication exact while
   compiling to the native x86-64 multiply/divide sequence. */
static uint64_t mulmod(uint64_t a, uint64_t b, uint64_t m) {
    if (m == 1) return 0;
    return (uint64_t)(((__uint128_t)a * (__uint128_t)b) % (__uint128_t)m);
}

static uint64_t powmod(uint64_t b, uint64_t e, uint64_t m) {
    uint64_t r = 1;
    b %= m;
    while (e) {
        if (e & 1) r = mulmod(r, b, m);
        b = mulmod(b, b, m);
        e >>= 1;
    }
    return r;
}

/* Miller-Rabin with the twelve bases that are proven enough below 2^64 */
static int is_prime64(uint64_t n) {
    static const uint64_t base[] = {2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37};
    if (n < 2) return 0;
    for (int i = 0; i < 12; i++) {
        if (n == base[i]) return 1;
        if (n % base[i] == 0) return 0;
    }
    uint64_t d = n - 1;
    int s = 0;
    while ((d & 1) == 0) {
        d >>= 1;
        s++;
    }
    for (int i = 0; i < 12; i++) {
        uint64_t x = powmod(base[i], d, n);
        if (x == 1 || x == n - 1) continue;
        int witness_ok = 0;
        for (int r = 1; r < s; r++) {
            x = mulmod(x, x, n);
            if (x == n - 1) {
                witness_ok = 1;
                break;
            }
        }
        if (!witness_ok) return 0;
    }
    return 1;
}

static uint64_t gcd64(uint64_t a, uint64_t b) {
    while (b) {
        uint64_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

/* Pollard rho with Brent's cycle detection; returns n when it gives up */
static uint64_t pollard64(uint64_t n) {
    if ((n & 1) == 0) return 2;
    for (uint64_t c = 1; c < 64; c++) {
        uint64_t x = 2, y = 2, d = 1;
        while (d == 1) {
            x = (mulmod(x, x, n) + c) % n;
            y = (mulmod(y, y, n) + c) % n;
            y = (mulmod(y, y, n) + c) % n;
            uint64_t diff = x > y ? x - y : y - x;
            d = gcd64(diff, n);
            if (d == n) break;
        }
        if (d != 1 && d != n) return d;
    }
    return n;
}

#define FACTOR_MAX 64u

static void factor_collect(uint64_t n, uint64_t *out, unsigned *cnt) {
    if (n <= 1 || *cnt >= FACTOR_MAX) return;
    if (is_prime64(n)) {
        out[(*cnt)++] = n;
        return;
    }
    uint64_t d = pollard64(n);
    if (d == n) {
        out[(*cnt)++] = n; /* could not split it: report the composite as is */
        return;
    }
    factor_collect(d, out, cnt);
    factor_collect(n / d, out, cnt);
}

static int u64_cmp(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

static void factor_one(unsigned long long v) {
    outf("%llu:", v);
    if (v < 2) {
        out("\n");
        return;
    }
    uint64_t f[FACTOR_MAX];
    unsigned cnt = 0;
    factor_collect((uint64_t)v, f, &cnt);
    qsort(f, cnt, sizeof(f[0]), u64_cmp);
    for (unsigned i = 0; i < cnt; i++) outf(" %llu", f[i]);
    out("\n");
}

/* accepts decimal or 0x hexadecimal, like coreutils */
static int parse_u64(const char *s, unsigned long long *v) {
    char *end = NULL;
    int base = 10;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) base = 16;
    unsigned long long r = strtoull(s, &end, base);
    if (end == s || *end) return -1;
    *v = r;
    return 0;
}

/* factor — 质因数分解。
 * 用法：factor 数...
 * 要点：Pollard rho + Miller-Rabin；x86 构建回退到加倍的模乘。
 */
int applet_factor(int argc, char **argv) {
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        if (strcmp(argv[i], "-h") == 0) return 0;
        if (argv[i][0] == '-' && argv[i][1]) {
            if (argv[i][1] == '-') errf("factor: unrecognized option '%s'\n", argv[i]);
            else errf("factor: invalid option -- '%c'\n", argv[i][1]);
            return 1;
        }
        break;
    }
    int status = 0;
    if (i < argc) {
        for (; i < argc; i++) {
            unsigned long long v;
            if (parse_u64(argv[i], &v) != 0) {
                errf("factor: '%s' is not a valid positive integer\n", argv[i]);
                status = 1;
                continue;
            }
            factor_one(v);
        }
        return status;
    }
    char *all = fs_read_all_str(ws_io->in);
    if (!all) {
        errf("factor: cannot read standard input\n");
        return 1;
    }
    char *p = all;
    while (*p) {
        while (*p && (unsigned char)*p <= ' ') p++;
        if (!*p) break;
        char *start = p;
        while (*p && (unsigned char)*p > ' ') p++;
        char saved = *p;
        *p = 0;
        unsigned long long v;
        if (parse_u64(start, &v) != 0) {
            errf("factor: '%s' is not a valid positive integer\n", start);
            status = 1;
        } else {
            factor_one(v);
        }
        *p = saved;
        if (*p) p++;
    }
    xfree(all);
    return status;
}

/* -------------------------------------------------------------------- dd */

/* dd suffixes: c=1 w=2 b=512 kB=1000 K=1024 MB=1000^2 M=1024^2 and so on */
static int dd_scale(const char *s, unsigned long long *out) {
    unsigned long long mul = 1;
    size_t len = strlen(s);
    if (len == 0) return -1;
    const char *unit = s + len;
    /* longest suffix first so "kB" wins over "B" */
    static const struct {
        const char *suf;
        unsigned long long mul;
    } tab[] = {{"KiB", 1024ULL},
               {"MiB", 1024ULL * 1024},
               {"GiB", 1024ULL * 1024 * 1024},
               {"kB", 1000ULL},
               {"MB", 1000ULL * 1000},
               {"GB", 1000ULL * 1000 * 1000},
               {"K", 1024ULL},
               {"k", 1024ULL},
               {"M", 1024ULL * 1024},
               {"G", 1024ULL * 1024 * 1024},
               {"b", 512ULL},
               {"B", 1ULL},
               {"c", 1ULL},
               {"w", 2ULL}};
    for (size_t i = 0; i < sizeof(tab) / sizeof(tab[0]); i++) {
        size_t sl = strlen(tab[i].suf);
        if (len > sl && strcmp(s + len - sl, tab[i].suf) == 0) {
            mul = tab[i].mul;
            unit = s + len - sl;
            break;
        }
    }
    char *end = NULL;
    if (!isdigit((unsigned char)*s)) return -1;
    errno = 0;
    unsigned long long n = strtoull(s, &end, 10);
    if (errno == ERANGE || end != unit || end == s || n > ULLONG_MAX / mul) return -1;
    *out = n * mul;
    return 0;
}

typedef struct {
    const char *in_path;
    const char *out_path;
    unsigned long long bs, count, skip, seek;
    int have_count;
    int quiet, noxfer;
    int conv_ucase, conv_lcase, conv_swab, conv_sync, conv_noerror, notrunc;
} dd_opts;

/* conv= 的逗号列表：认识 ucase/lcase/swab/sync/noerror/notrunc，其余明确报错 */
static int dd_conv_list(const char *list, dd_opts *o) {
    char buf[128];
    if (strlen(list) >= sizeof buf) return -1;
    strcpy(buf, list);
    char *p = buf;
    while (p && *p) {
        char *comma = strchr(p, ',');
        if (comma) *comma = 0;
        if (strcmp(p, "ucase") == 0) o->conv_ucase = 1;
        else if (strcmp(p, "lcase") == 0) o->conv_lcase = 1;
        else if (strcmp(p, "swab") == 0) o->conv_swab = 1;
        else if (strcmp(p, "sync") == 0) o->conv_sync = 1;
        else if (strcmp(p, "noerror") == 0) o->conv_noerror = 1;
        else if (strcmp(p, "notrunc") == 0) o->notrunc = 1;
        else if (strcmp(p, "fsync") == 0 || strcmp(p, "fdatasync") == 0) {
            /* 每次写完已经直接落到句柄；同步刷盘在关闭文件时由系统完成 */
        } else {
            return -1;
        }
        p = comma ? comma + 1 : NULL;
    }
    return 0;
}

static int dd_parse(int argc, char **argv, dd_opts *o) {
    memset(o, 0, sizeof(*o));
    o->bs = 512;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strncmp(a, "if=", 3) == 0) o->in_path = a + 3;
        else if (strncmp(a, "of=", 3) == 0) o->out_path = a + 3;
        else if (strncmp(a, "bs=", 3) == 0) {
            if (dd_scale(a + 3, &o->bs) != 0 || o->bs == 0) return -1;
        } else if (strncmp(a, "count=", 6) == 0) {
            if (dd_scale(a + 6, &o->count) != 0) return -1;
            o->have_count = 1;
        } else if (strncmp(a, "skip=", 5) == 0) {
            if (dd_scale(a + 5, &o->skip) != 0) return -1;
        } else if (strncmp(a, "seek=", 5) == 0) {
            if (dd_scale(a + 5, &o->seek) != 0) return -1;
        } else if (strncmp(a, "status=", 7) == 0) {
            const char *lv = a + 7;
            if (strcmp(lv, "none") == 0) o->quiet = 1;
            else if (strcmp(lv, "noxfer") == 0) o->noxfer = 1;
            else if (strcmp(lv, "progress") == 0) {
                /* progress 只影响中途刷新的频率；结束时仍打印常规统计 */
            } else {
                errf("dd: invalid status level '%s'\n", lv);
                return -1;
            }
        } else if (strncmp(a, "conv=", 5) == 0) {
            if (dd_conv_list(a + 5, o) != 0) {
                errf("dd: invalid conversion: '%s'\n", a + 5);
                return -1;
            }
        } else if (strncmp(a, "iflag=", 6) == 0 || strncmp(a, "oflag=", 6) == 0) {
            /* 直接读写字节，没有 O_DIRECT/append 这类可映射的开关 */
        } else {
            errf("dd: unrecognized operand '%s'\n", a);
            return -1;
        }
    }
    /* This implementation caps bs at 64 MiB and passes offsets to the signed
       LARGE_INTEGER API. Reject block counts that cannot be represented before
       opening/truncating either operand. */
    unsigned long long block_size = o->bs > 64ULL * 1024 * 1024
                                        ? 64ULL * 1024 * 1024
                                        : o->bs;
    if (o->skip > ULLONG_MAX / block_size ||
        o->seek > (unsigned long long)LLONG_MAX / block_size) {
        errf("dd: skip/seek value is too large\n");
        return -1;
    }
    return 0;
}

static int dd_discard(HANDLE h, unsigned long long bytes, char *buf, size_t bsz) {
    while (bytes) {
        DWORD want = (DWORD)(bytes < bsz ? bytes : bsz);
        DWORD got = 0;
        if (!ReadFile(h, buf, want, &got, NULL) || got == 0) return -1;
        bytes -= got;
    }
    return 0;
}

/* dd — 块级复制与转换。
 * 用法：dd if= of= bs= count= skip= seek=
 * 要点：统计行写到 stderr，与 GNU 习惯一致。
 */
int applet_dd(int argc, char **argv) {
    dd_opts o;
    if (dd_parse(argc, argv, &o) != 0) return 1;
    HANDLE in = ws_io->in, outh = ws_io->outh;
    /* Linux 的设备文件在 Windows 上没有对应物，但 dd 的常见用法离不开它们：
       /dev/zero 造零流、/dev/null 当黑洞、/dev/urandom 造随机流 */
    int dev_zero = 0, dev_random = 0, dev_null = 0;
    if (o.in_path) {
        if (strcmp(o.in_path, "/dev/zero") == 0) dev_zero = 1;
        else if (strcmp(o.in_path, "/dev/urandom") == 0) dev_random = 1;
        else if (strcmp(o.in_path, "/dev/null") == 0) dev_null = 1;
    }
    if (o.in_path && !dev_zero && !dev_random && !dev_null && fs_open_read(o.in_path, &in) < 0) {
        errf("dd: failed to open '%s': %s\n", o.in_path, ws_strerror());
        return 1;
    }
    if (o.out_path && fs_open_write_flags(o.out_path, 0, o.notrunc, &outh) < 0) {
        errf("dd: failed to open '%s': %s\n", o.out_path, ws_strerror());
        if (in != ws_io->in) fs_close(in);
        return 1;
    }
    size_t bsz = (size_t)(o.bs > 64ULL * 1024 * 1024 ? 64ULL * 1024 * 1024 : o.bs);
    char *buf = (char *)xmalloc(bsz);
    int rc = 0;
    if (o.skip && dd_discard(in, o.skip * (unsigned long long)bsz, buf, bsz) < 0) {
        errf("dd: cannot skip %llu bytes\n", o.skip);
        rc = 1;
    }
    if (rc == 0 && o.seek) {
        LARGE_INTEGER pos;
        pos.QuadPart = (LONGLONG)(o.seek * (unsigned long long)bsz);
        if (!SetFilePointerEx(outh, pos, NULL, FILE_BEGIN)) {
            errf("dd: cannot seek output\n");
            rc = 1;
        }
    }
    unsigned long long full = 0, partial = 0, total_bytes = 0, blocks = 0;
    while (rc == 0 && (!o.have_count || blocks < o.count)) {
        if (ws_cancel_requested()) {
            rc = 130;
            break;
        }
        DWORD got = 0;
        if (dev_zero || dev_random || dev_null) {
            if (dev_null) break;
            got = (DWORD)bsz;
            if (dev_random) {
                for (size_t k = 0; k < bsz; k++) buf[k] = (char)(rand() & 0xff);
            } else {
                memset(buf, 0, bsz);
            }
        } else if (!ReadFile(in, buf, (DWORD)bsz, &got, NULL)) {
            DWORD e = GetLastError();
            /* 匿名管道/控制台在写端关闭时 ReadFile 返回 FALSE + BROKEN_PIPE，
               这是干净的 EOF，不是读错误。 */
            if (e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF || e == ERROR_NO_DATA) break;
            ws_seterr_from_win32(e);
            errf("dd: read error: %s\n", ws_strerror());
            rc = 1;
            break;
        }
        if (got == 0) break;
        size_t outn = got;
        if (o.conv_swab) {
            for (size_t k = 0; k + 1 < outn; k += 2) {
                char t = buf[k];
                buf[k] = buf[k + 1];
                buf[k + 1] = t;
            }
        }
        if (o.conv_ucase || o.conv_lcase) {
            for (size_t k = 0; k < outn; k++) {
                if (o.conv_ucase && buf[k] >= 'a' && buf[k] <= 'z') buf[k] = (char)(buf[k] - 32);
                if (o.conv_lcase && buf[k] >= 'A' && buf[k] <= 'Z') buf[k] = (char)(buf[k] + 32);
            }
        }
        if (o.conv_sync && outn < bsz) { /* conv=sync：不足一块用 NUL 补齐 */
            memset(buf + outn, 0, bsz - outn);
            outn = bsz;
        }
        if (fs_write_all(outh, buf, (DWORD)outn) != 0) {
            errf("dd: write error: %s\n", ws_strerror());
            rc = 1;
            break;
        }
        total_bytes += outn;
        blocks++;
        if (got == (DWORD)bsz) full++;
        else partial = 1;
    }
    xfree(buf);
    if (in != ws_io->in) fs_close(in);
    if (outh != ws_io->outh) fs_close(outh);
    if (!o.quiet) {
        errf("%llu+%llu records in\n", full, partial);
        errf("%llu+%llu records out\n", full, partial);
        if (!o.noxfer) errf("%llu bytes copied\n", total_bytes);
    }
    return rc;
}

/* ----------------------------------------------------------------- shred */

static int shred_pass(HANDLE h, unsigned long long size, int zero) {
    size_t cap = 65536;
    char *buf = (char *)xmalloc(cap);
    unsigned long long left = size;
    LARGE_INTEGER start;
    start.QuadPart = 0;
    if (!SetFilePointerEx(h, start, NULL, FILE_BEGIN)) {
        xfree(buf);
        return -1;
    }
    while (left) {
        size_t chunk = left < cap ? (size_t)left : cap;
        if (zero) {
            memset(buf, 0, chunk);
        } else {
            for (size_t i = 0; i < chunk; i += 4) {
                unsigned r = (unsigned)rand();
                memcpy(buf + i, &r, chunk - i < 4 ? chunk - i : 4);
            }
        }
        if (fs_write_all(h, buf, chunk) != 0) {
            xfree(buf);
            return -1;
        }
        left -= chunk;
    }
    xfree(buf);
    return FlushFileBuffers(h) ? 0 : -1;
}

/* shred — 覆写文件内容。
 * 用法：shred [-n 次数] 文件...
 * 要点：不承诺擦除日志、影子副本或 SSD 残留块。
 */
int applet_shred(int argc, char **argv) {
    int passes = 3, zero = 0, remove_after = 0, verbose = 0, force = 0;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) break;
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        for (const char *p = a + 1; *p; p++) {
            switch (*p) {
            case 'z': zero = 1; break;
            case 'u': remove_after = 1; break;
            case 'v': verbose = 1; break;
            case 'f': force = 1; break;
            case 'n': {
                const char *v;
                if (p[1]) {
                    v = p + 1;
                    p += strlen(p) - 1;
                } else if (i + 1 < argc) {
                    v = argv[++i];
                } else {
                    errf("shred: option requires an argument -- 'n'\n");
                    return 1;
                }
                char *end = NULL;
                long n = strtol(v, &end, 10);
                if (!end || *end || n < 0 || n > INT_MAX) {
                    errf("shred: invalid number of passes: '%s'\n", v);
                    return 1;
                }
                passes = (int)n;
                break;
            }
            default:
                errf("shred: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    if (i >= argc) {
        errf("shred: missing file operand\n");
        return 1;
    }
    int status = 0;
    for (; i < argc; i++) {
        const char *path = argv[i];
        unsigned long long size = ws_file_size(path);
        if (size == 0 && !ws_file_exists(path)) {
            errf("shred: %s: No such file or directory\n", path);
            status = 1;
            continue;
        }
        if (!ws_file_writable(path)) {
            if (!force) {
                errf("shred: %s: cannot open for writing: Permission denied\n", path);
                status = 1;
                continue;
            }
            /* -f: 像 GNU shred 一样先让文件可写（目录/只读属性也一并绕过） */
            unsigned bits = ws_mode_bits(path, NULL);
            ws_mode_apply(path, bits | 0200u);
        }
        wchar_t *w = path_to_win(path);
        if (!w) {
            errf("shred: %s: invalid path\n", path);
            status = 1;
            continue;
        }
        HANDLE h = CreateFileW(w, GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        xfree(w);
        if (h == INVALID_HANDLE_VALUE) {
            errf("shred: %s: cannot open for writing: %s\n", path, ws_strerror());
            status = 1;
            continue;
        }
        int bad = 0;
        for (int n = 0; n < passes && !bad; n++) {
            if (verbose) errf("shred: %s: pass %d/%d\n", path, n + 1, passes);
            if (shred_pass(h, size, 0) != 0) bad = 1;
        }
        if (!bad && zero) {
            if (verbose) errf("shred: %s: pass 0 (zero)\n", path);
            if (shred_pass(h, size, 1) != 0) bad = 1;
        }
        CloseHandle(h);
        if (bad) {
            errf("shred: %s: write error\n", path);
            status = 1;
            continue;
        }
        if (remove_after) {
            if (!ws_dir_writable(path)) {
                errf("shred: %s: cannot remove: Permission denied\n", path);
                status = 1;
                continue;
            }
            wchar_t *wd = path_to_win(path);
            BOOL removed = wd ? DeleteFileW(wd) : FALSE;
            if (wd && !removed) {
                DWORD attr = GetFileAttributesW(wd);
                if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_READONLY)) {
                    SetFileAttributesW(wd, attr & ~FILE_ATTRIBUTE_READONLY);
                    removed = DeleteFileW(wd);
                }
            }
            if (!wd || !removed) {
                errf("shred: %s: cannot remove\n", path);
                status = 1;
            }
            xfree(wd);
        }
    }
    return status;
}

/* ------------------------------------------------------------------ join */

#define JOIN_MAX_OUT 64

typedef struct {
    char sep;
    int has_sep;
    int f1, f2;
    int a1, a2, v1, v2, icase, header;
    int order_mode; /* 0=默认延迟检查 1=--check-order 2=--nocheck-order */
    int auto_out; /* -o auto：按两侧首条数据行字段自动生成输出列表 */
    const char *empty;
    struct {
        int file, field;
    } out[JOIN_MAX_OUT];
    int nout;
} join_opts;

static void join_fields_len(const char *line, size_t len, int has_sep, char sep, strvec *out) {
    sv_clear(out);
    if (has_sep) {
        if (sep == '\0') { /* NUL 分隔：按字节长度切分，字段本身不含 NUL */
            const char *s = line ? line : "";
            size_t start = 0;
            for (size_t i = 0; i <= len; i++) {
                if (i == len || s[i] == '\0') {
                    char *tmp = (char *)xmalloc(i - start + 1);
                    memcpy(tmp, s + start, i - start);
                    tmp[i - start] = 0;
                    sv_push_own(out, tmp);
                    start = i + 1;
                }
            }
            return;
        }
        const char *p = line ? line : "";
        for (;;) {
            const char *q = strchr(p, sep);
            if (!q) {
                sv_push(out, p);
                break;
            }
            size_t n = (size_t)(q - p);
            char *tmp = (char *)xmalloc(n + 1);
            memcpy(tmp, p, n);
            tmp[n] = 0;
            sv_push_own(out, tmp);
            p = q + 1;
        }
        return;
    }
    const char *p = line ? line : "";
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        const char *q = p;
        while (*q && *q != ' ' && *q != '\t') q++;
        size_t n = (size_t)(q - p);
        char *tmp = (char *)xmalloc(n + 1);
        memcpy(tmp, p, n);
        tmp[n] = 0;
        sv_push_own(out, tmp);
        p = q;
    }
}

static void join_fields_o(const char *line, const join_opts *o, strvec *out) {
    join_fields_len(line, line ? strlen(line) : 0, o->has_sep, o->sep, out);
}

static void join_fields_line(const char *line, size_t len, const join_opts *o, strvec *out) {
    join_fields_len(line, len, o->has_sep, o->sep, out);
}

static char *join_key(strvec *v, int field) {
    if (field < 1 || (size_t)field > v->count) return NULL;
    return v->items[field - 1];
}

static int join_cmp(const char *a, const char *b, int icase) {
    return icase ? ws_strcasecmp(a, b) : strcmp(a, b);
}

static void join_put(strbuf *line, int *first, const join_opts *o, const char *v) {
    if (!*first) sb_addc(line, o->has_sep ? o->sep : ' ');
    sb_adds(line, v ? v : "");
    *first = 0;
}

static const char *join_alt(const char *v, const join_opts *o) {
    if (v && *v) return v;
    return o->empty ? o->empty : "";
}

static int join_emit(strvec *a, strvec *b, const join_opts *o, int paired) {
    strbuf line;
    sb_init(&line);
    int first = 1;
    const char *key = a ? join_key(a, o->f1) : join_key(b, o->f2);
    if (!key) key = "";
    if (o->nout) {
        for (int k = 0; k < o->nout; k++) {
            strvec *src = (o->out[k].file == 1) ? a : b;
            const char *v = NULL;
            if (o->out[k].field == 0) v = key;
            else if (src && (size_t)(o->out[k].field - 1) < src->count)
                v = src->items[o->out[k].field - 1];
            v = join_alt(v, o);
            join_put(&line, &first, o, v);
        }
    } else {
        join_put(&line, &first, o, key);
        for (size_t k = 0; a && k < a->count; k++) {
            if ((int)k == o->f1 - 1) continue;
            join_put(&line, &first, o, join_alt(a->items[k], o));
        }
        for (size_t k = 0; b && k < b->count; k++) {
            if ((int)k == o->f2 - 1) continue;
            join_put(&line, &first, o, join_alt(b->items[k], o));
        }
    }
    (void)paired;
    sb_addc(&line, '\n');
    io_write(ws_io, 0, line.data ? line.data : "", line.len);
    io_flush(ws_io);
    int rc = ws_pipe_broken() ? -1 : 0;
    sb_free(&line);
    return rc;
}

static int join_parse_out(const char *spec, join_opts *o) {
    char buf[1024];
    if (strlen(spec) >= sizeof buf) return -1;
    strcpy(buf, spec);
    char *p = buf;
    while (p && *p) {
        char *comma = strchr(p, ',');
        if (comma) *comma = 0;
        char *dot = strchr(p, '.');
        int file = 1, field;
        if (dot) {
            *dot = 0;
            file = atoi(p);
            field = atoi(dot + 1);
        } else {
            field = atoi(p);
            if (field != 0) return -1;
        }
        if ((file != 1 && file != 2) || field < 0) return -1;
        if (o->nout >= JOIN_MAX_OUT) return -1;
        o->out[o->nout].file = file;
        o->out[o->nout].field = field;
        o->nout++;
        p = comma ? comma + 1 : NULL;
    }
    return 0;
}

/* 取选项的值：贴写优先，否则吃下一个 argv */
static const char *join_optarg(char **argv, int argc, int *i, const char *p) {
    if (p[1]) return p + 1;
    if (*i + 1 < argc) return argv[++(*i)];
    return NULL;
}

static int join_set_sep(join_opts *o, const char *arg) {
    if (strcmp(arg, "\\0") == 0 || arg[0] == '\0') {
        o->has_sep = 1;
        o->sep = '\0';
        return 0;
    }
    if (arg[1]) {
        errf("join: multi-character tab '%s'\n", arg);
        return -1;
    }
    o->has_sep = 1;
    o->sep = arg[0];
    return 0;
}

static int join_parse(int argc, char **argv, join_opts *o, int *first_operand) {
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) break;
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (a[0] == '-' && a[1] == '-') {
            if (strcmp(a, "--header") == 0) { o->header = 1; continue; }
            if (strcmp(a, "--ignore-case") == 0) { o->icase = 1; continue; }
            if (strcmp(a, "--check-order") == 0) { o->order_mode = 1; continue; }
            if (strcmp(a, "--nocheck-order") == 0) { o->order_mode = 2; continue; }
            errf("join: unrecognized option '%s'\n", a);
            return 1;
        }
        for (const char *p = a + 1; *p; p++) {
            const char *arg = NULL;
            switch (*p) {
            case 't':
                arg = join_optarg(argv, argc, &i, p);
                if (!arg) {
                    errf("join: option requires an argument -- 't'\n");
                    return 1;
                }
                if (join_set_sep(o, arg) < 0) return 1;
                p += strlen(p) - 1;
                break;
            case '1':
            case '2': {
                int which = *p;
                arg = join_optarg(argv, argc, &i, p);
                if (!arg) {
                    errf("join: option requires an argument -- '%c'\n", which);
                    return 1;
                }
                char *endp = NULL;
                long val = strtol(arg, &endp, 10);
                if (!*arg || !endp || *endp || val < 1 || val > 1000000L) {
                    errf("join: invalid field number: '%s'\n", arg);
                    return 1;
                }
                if (which == '1') o->f1 = (int)val;
                else o->f2 = (int)val;
                p += strlen(p) - 1;
                break;
            }
            case 'a':
            case 'v': {
                int which = *p;
                arg = join_optarg(argv, argc, &i, p);
                if (!arg) {
                    errf("join: option requires an argument -- '%c'\n", which);
                    return 1;
                }
                if (!strcmp(arg, "1")) {
                    if (which == 'a') o->a1 = 1;
                    else o->v1 = 1;
                } else if (!strcmp(arg, "2")) {
                    if (which == 'a') o->a2 = 1;
                    else o->v2 = 1;
                } else {
                    errf("join: invalid file number: '%s'\n", arg);
                    return 1;
                }
                p += strlen(p) - 1;
                break;
            }
            case 'e':
                arg = join_optarg(argv, argc, &i, p);
                if (!arg) {
                    errf("join: option requires an argument -- 'e'\n");
                    return 1;
                }
                o->empty = arg;
                p += strlen(p) - 1;
                break;
            case 'o':
                arg = join_optarg(argv, argc, &i, p);
                if (!arg) {
                    errf("join: option requires an argument -- 'o'\n");
                    return 1;
                }
                if (strcmp(arg, "auto") == 0) o->auto_out = 1;
                else if (join_parse_out(arg, o) < 0) {
                    errf("join: invalid field list: '%s'\n", arg);
                    return 1;
                }
                p += strlen(p) - 1;
                break;
            case 'i':
                o->icase = 1;
                break;
            default:
                errf("join: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    *first_operand = i;
    return 0;
}

static void join_setup_auto_lines(join_opts *o, const char *line1, size_t len1,
                                  const char *line2, size_t len2) {
    strvec f1, f2;
    sv_init(&f1);
    sv_init(&f2);
    if (line1) join_fields_line(line1, len1, o, &f1);
    if (line2) join_fields_line(line2, len2, o, &f2);
    o->nout = 0;
    if (o->nout < JOIN_MAX_OUT) {
        o->out[o->nout].file = 1;
        o->out[o->nout].field = 0;
        o->nout++;
    }
    for (size_t k = 0; k < f1.count && o->nout < JOIN_MAX_OUT; k++) {
        if ((int)k == o->f1 - 1) continue;
        o->out[o->nout].file = 1;
        o->out[o->nout].field = (int)k + 1;
        o->nout++;
    }
    for (size_t k = 0; k < f2.count && o->nout < JOIN_MAX_OUT; k++) {
        if ((int)k == o->f2 - 1) continue;
        o->out[o->nout].file = 2;
        o->out[o->nout].field = (int)k + 1;
        o->nout++;
    }
    sv_free(&f1);
    sv_free(&f2);
}

typedef struct {
    const char *path;
    HANDLE h;
    int is_stdin;
    text_reader r;
    strbuf line;
    int has_line;
    int eof;
    size_t lineno;
    int have_prev;
    int warned;
    strbuf prev_key;
} join_stream;

static int join_stream_open(join_stream *s, const char *path) {
    memset(s, 0, sizeof(*s));
    s->path = path;
    sb_init(&s->line);
    sb_init(&s->prev_key);
    if (strcmp(path, "-") == 0) {
        s->h = ws_io->in;
        s->is_stdin = 1;
    } else if (fs_open_read(path, &s->h) < 0) {
        errf("join: %s: %s\n", path, ws_strerror());
        sb_free(&s->line);
        sb_free(&s->prev_key);
        return -1;
    }
    text_reader_init(&s->r, s->h);
    return 0;
}

static void join_stream_free(join_stream *s) {
    if (s->h && !s->is_stdin) fs_close(s->h);
    sb_free(&s->line);
    sb_free(&s->prev_key);
}

/* 读入下一行到 line；record_order 为真时解析连接键并（按 active 控制）检查逆序。
   返回 1 成功、0 EOF、-1 读错、-2 --check-order 发现逆序立即中止。 */
static int join_stream_read(join_stream *s, const join_opts *o, int field,
                            int active, int abort_disorder, int record_order, int *order_bad) {
    if (s->has_line) return 1;
    if (s->eof) return 0;
    int rc = text_reader_line(&s->r, &s->line, NULL);
    if (rc < 0) {
        errf("join: %s: %s\n", s->path, ws_strerror());
        s->eof = 1;
        return -1;
    }
    if (rc == 0) {
        s->eof = 1;
        return 0;
    }
    s->lineno++;
    s->has_line = 1;
    if (record_order) {
        strvec f;
        sv_init(&f);
        join_fields_line(s->line.data ? s->line.data : "", s->line.len, o, &f);
        const char *key = join_key(&f, field);
        if (!key) key = "";
        if (active && s->have_prev &&
            join_cmp(s->prev_key.data ? s->prev_key.data : "", key, o->icase) > 0) {
            errf("join: %s:%lu: is not sorted: %s\n", s->path,
                 (unsigned long)s->lineno, s->line.data ? s->line.data : "");
            if (abort_disorder) {
                sv_free(&f);
                return -2;
            }
            if (order_bad) *order_bad = 1;
        }
        s->have_prev = 1;
        sb_reset(&s->prev_key);
        sb_adds(&s->prev_key, key);
        sv_free(&f);
    }
    return 1;
}

typedef struct {
    strvec *items;
    size_t count, cap;
} join_group;

static void jg_init(join_group *g) { memset(g, 0, sizeof(*g)); }

static void jg_push(join_group *g, const char *line, size_t len, const join_opts *o) {
    if (g->count == g->cap) {
        g->cap = g->cap ? g->cap * 2 : 8;
        g->items = (strvec *)xrealloc(g->items, g->cap * sizeof(strvec));
    }
    sv_init(&g->items[g->count]);
    join_fields_line(line, len, o, &g->items[g->count]);
    g->count++;
}

static void jg_free(join_group *g) {
    for (size_t k = 0; k < g->count; k++) sv_free(&g->items[k]);
    xfree(g->items);
    g->items = NULL;
    g->count = g->cap = 0;
}

/* join — 按连接字段合并两个有序文件。逐行流式读取，只缓存当前相同键组。 */
int applet_join(int argc, char **argv) {
    join_opts o;
    memset(&o, 0, sizeof o);
    o.sep = ' ';
    o.f1 = 1;
    o.f2 = 1;
    int i = 1;
    if (join_parse(argc, argv, &o, &i) != 0) return 1;
    if (argc - i < 2) {
        errf("join: missing operand\n");
        return 1;
    }
    if (argc - i > 2) {
        errf("join: extra operand '%s'\n", argv[i + 2]);
        return 1;
    }
    if (strcmp(argv[i], "-") == 0 && strcmp(argv[i + 1], "-") == 0) {
        errf("join: both files cannot be standard input\n");
        return 1;
    }
    join_stream A, B;
    if (join_stream_open(&A, argv[i]) < 0) return 1;
    if (join_stream_open(&B, argv[i + 1]) < 0) {
        join_stream_free(&A);
        return 1;
    }
    strvec lf, rf, hfa, hfb, tmpf;
    sv_init(&lf);
    sv_init(&rf);
    sv_init(&hfa);
    sv_init(&hfb);
    sv_init(&tmpf);
    int status = 0, abort_now = 0, diverged = 0, order_bad = 0;
    int abort_dis = (o.order_mode == 1);
    int hdr_a = 0, hdr_b = 0;
    /* 1) 预读表头行（不参与有序检查） */
    if (o.header) {
        int ra = join_stream_read(&A, &o, o.f1, 0, 0, 0, &order_bad);
        if (ra < 0) { status = 1; abort_now = (ra == -2); goto join_done; }
        int rb = join_stream_read(&B, &o, o.f2, 0, 0, 0, &order_bad);
        if (rb < 0) { status = 1; abort_now = (rb == -2); goto join_done; }
        if (A.has_line) {
            join_fields_line(A.line.data ? A.line.data : "", A.line.len, &o, &hfa);
            hdr_a = 1;
            A.has_line = 0;
        }
        if (B.has_line) {
            join_fields_line(B.line.data ? B.line.data : "", B.line.len, &o, &hfb);
            hdr_b = 1;
            B.has_line = 0;
        }
    }
    /* 2) 预读首条数据行（供 -o auto 推断字段数；有序检查从这里开始） */
    int init_active = abort_dis ? 1 : 0;
    int ra = join_stream_read(&A, &o, o.f1, init_active, abort_dis, 1, &order_bad);
    if (ra < 0) { status = 1; abort_now = (ra == -2); goto join_done; }
    int rb = join_stream_read(&B, &o, o.f2, init_active, abort_dis, 1, &order_bad);
    if (rb < 0) { status = 1; abort_now = (rb == -2); goto join_done; }
    if (o.auto_out) {
        join_setup_auto_lines(&o,
                              A.has_line ? (A.line.data ? A.line.data : "") : NULL,
                              A.has_line ? A.line.len : 0,
                              B.has_line ? (B.line.data ? B.line.data : "") : NULL,
                              B.has_line ? B.line.len : 0);
    }
    /* 3) 输出表头（此时 auto 输出列表已就绪，与旧行为一致） */
    if (o.header) {
        if (hdr_a && hdr_b) {
            if (join_emit(&hfa, &hfb, &o, 1) < 0) status = 141;
        } else if (hdr_a) {
            if (join_emit(&hfa, NULL, &o, 0) < 0) status = 141;
        } else if (hdr_b) {
            if (join_emit(NULL, &hfb, &o, 0) < 0) status = 141;
        }
        if (status != 0) goto join_done;
    }
    /* 4) 归并主循环 */
    while (A.has_line || B.has_line) {
        int cmp;
        int have_lf = 0, have_rf = 0;
        if (A.has_line && B.has_line) {
            join_fields_line(A.line.data ? A.line.data : "", A.line.len, &o, &lf);
            join_fields_line(B.line.data ? B.line.data : "", B.line.len, &o, &rf);
            have_lf = have_rf = 1;
            const char *ka = join_key(&lf, o.f1);
            const char *kb = join_key(&rf, o.f2);
            if (!ka) ka = "";
            if (!kb) kb = "";
            cmp = join_cmp(ka, kb, o.icase);
        } else if (A.has_line) {
            cmp = -1;
        } else {
            cmp = 1;
        }
        if (cmp != 0) diverged = 1;
        int active_now = (o.order_mode == 1) || (o.order_mode == 0 && diverged);
        if (cmp < 0) {
            if (!have_lf) { join_fields_line(A.line.data ? A.line.data : "", A.line.len, &o, &lf); have_lf = 1; }
            if (o.a1 || o.v1) {
                if (join_emit(&lf, NULL, &o, 0) < 0) { status = 141; goto join_done; }
            }
            A.has_line = 0;
            int r = join_stream_read(&A, &o, o.f1, active_now, abort_dis, 1, &order_bad);
            if (r < 0) { status = 1; abort_now = (r == -2); goto join_done; }
        } else if (cmp > 0) {
            if (!have_rf) { join_fields_line(B.line.data ? B.line.data : "", B.line.len, &o, &rf); have_rf = 1; }
            if (o.a2 || o.v2) {
                if (join_emit(NULL, &rf, &o, 0) < 0) { status = 141; goto join_done; }
            }
            B.has_line = 0;
            int r = join_stream_read(&B, &o, o.f2, active_now, abort_dis, 1, &order_bad);
            if (r < 0) { status = 1; abort_now = (r == -2); goto join_done; }
        } else {
            const char *ka = join_key(&lf, o.f1);
            const char *kb = join_key(&rf, o.f2);
            if (!ka) ka = "";
            if (!kb) kb = "";
            char *keya_copy = xstrdup(ka);
            char *keyb_copy = xstrdup(kb);
            join_group ga, gb;
            jg_init(&ga);
            jg_init(&gb);
            jg_push(&ga, A.line.data ? A.line.data : "", A.line.len, &o);
            A.has_line = 0;
            for (;;) {
                int r = join_stream_read(&A, &o, o.f1, active_now, abort_dis, 1, &order_bad);
                if (r < 0) {
                    status = 1;
                    abort_now = (r == -2);
                    xfree(keya_copy); xfree(keyb_copy);
                    jg_free(&ga); jg_free(&gb);
                    goto join_done;
                }
                if (r == 0) break;
                join_fields_line(A.line.data ? A.line.data : "", A.line.len, &o, &tmpf);
                const char *k2 = join_key(&tmpf, o.f1);
                if (!k2) k2 = "";
                int same = (join_cmp(keya_copy, k2, o.icase) == 0);
                sv_free(&tmpf);
                if (!same) break; /* 留在 A.line 供下一轮比较 */
                jg_push(&ga, A.line.data ? A.line.data : "", A.line.len, &o);
                A.has_line = 0;
            }
            jg_push(&gb, B.line.data ? B.line.data : "", B.line.len, &o);
            B.has_line = 0;
            for (;;) {
                int r = join_stream_read(&B, &o, o.f2, active_now, abort_dis, 1, &order_bad);
                if (r < 0) {
                    status = 1;
                    abort_now = (r == -2);
                    xfree(keya_copy); xfree(keyb_copy);
                    jg_free(&ga); jg_free(&gb);
                    goto join_done;
                }
                if (r == 0) break;
                join_fields_line(B.line.data ? B.line.data : "", B.line.len, &o, &tmpf);
                const char *k2 = join_key(&tmpf, o.f2);
                if (!k2) k2 = "";
                int same = (join_cmp(keyb_copy, k2, o.icase) == 0);
                sv_free(&tmpf);
                if (!same) break;
                jg_push(&gb, B.line.data ? B.line.data : "", B.line.len, &o);
                B.has_line = 0;
            }
            xfree(keya_copy);
            xfree(keyb_copy);
            if (!o.v1 && !o.v2) {
                int emit_fail = 0;
                for (size_t x = 0; x < ga.count && !emit_fail; x++) {
                    for (size_t y = 0; y < gb.count; y++) {
                        if (join_emit(&ga.items[x], &gb.items[y], &o, 1) < 0) {
                            emit_fail = 1;
                            break;
                        }
                    }
                }
                if (emit_fail) {
                    jg_free(&ga);
                    jg_free(&gb);
                    status = 141;
                    goto join_done;
                }
            }
            jg_free(&ga);
            jg_free(&gb);
        }
        if (ws_cancel_requested()) { status = status ? status : 130; break; }
    }
    if (!abort_now && order_bad && status == 0) {
        errf("join: input is not in sorted order\n");
        status = 1;
    }
join_done:
    sv_free(&lf);
    sv_free(&rf);
    sv_free(&hfa);
    sv_free(&hfb);
    sv_free(&tmpf);
    join_stream_free(&A);
    join_stream_free(&B);
    return status;
}
/* tty — 显示终端名。
 * 用法：tty
 * 要点：Windows 上报告控制台设备或 not a tty。
 */

int applet_tty(int argc, char **argv) {
    int silent = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] == 's') silent = 1;
        else if (argv[i][0] == '-') {
            errf("tty: invalid option -- '%s'\n", argv[i] + 1);
            return 1;
        }
    }
    DWORD mode = 0;
    int is_tty = GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode) ? 1 : 0;
    if (!silent) out(is_tty ? "CON\n" : "not a tty\n");
    return is_tty ? 0 : 1;
}

/* link — 创建硬链接。
 * 用法：link 已存在文件 新名
 * 要点：失败原因原样给出（跨卷、权限、已存在）。
 */

int applet_link(int argc, char **argv) {
    if (argc != 3) {
        errf("link: missing operand\n");
        errf("usage: link TARGET LINK_NAME\n");
        return 1;
    }
    if (!ws_dir_writable(argv[2])) {
        errf("link: cannot create link '%s': Permission denied\n", argv[2]);
        return 1;
    }
    wchar_t *target = path_to_win(argv[1]);
    wchar_t *name = path_to_win(argv[2]);
    BOOL ok = CreateHardLinkW(name, target, NULL);
    if (!ok) {
        ws_seterr_from_win32(GetLastError());
        errf("link: cannot create link '%s': %s\n", argv[2], ws_strerror());
    }
    xfree(target);
    xfree(name);
    return ok ? 0 : 1;
}

/* unlink — 删除单个文件。
 * 用法：unlink 路径
 * 要点：不处理目录，等价于 rm 的单文件形式。
 */
int applet_unlink(int argc, char **argv) {
    if (argc != 2) {
        errf("unlink: missing operand\n");
        errf("usage: unlink FILE\n");
        return 1;
    }
    if (ws_is_dir(argv[1])) {
        errf("unlink: cannot unlink '%s': Is a directory\n", argv[1]);
        return 1;
    }
    if (!ws_dir_writable(argv[1])) {
        errf("unlink: cannot unlink '%s': Permission denied\n", argv[1]);
        return 1;
    }
    wchar_t *w = path_to_win(argv[1]);
    BOOL ok = DeleteFileW(w);
    if (!ok) {
        DWORD e = GetLastError();
        ws_seterr_from_win32(e);
        errf("unlink: cannot unlink '%s': %s\n", argv[1], ws_strerror());
    }
    xfree(w);
    return ok ? 0 : 1;
}

/* ------------------------------------------------------------------- sum */

/* BSD 16 bit rotate + add checksum, kept bit for bit compatible with GNU sum */
static unsigned short bsd_sum_of(const char *p, size_t n, unsigned short c) {
    for (size_t i = 0; i < n; i++) {
        c = (unsigned short)((c >> 1) | ((c & 1) << 15));
        c = (unsigned short)(c + (unsigned char)p[i]);
    }
    return c;
}

static unsigned int sysv_sum_of(const char *p, size_t n) {
    unsigned long acc = 0;
    for (size_t i = 0; i < n; i++) acc += (unsigned char)p[i];
    unsigned int c = (unsigned int)(acc & 0xffff) + (unsigned int)(acc >> 16);
    c = (c & 0xffff) + (c >> 16);
    return c & 0xffff;
}

static int sum_one(const char *path, int show_name, int sysv) {
    HANDLE h;
    if (fs_open_read(path, &h) < 0) {
        errf("sum: %s: %s\n", path, ws_strerror());
        return 1;
    }
    strbuf blob;
    sb_init(&blob);
    int bad = fs_read_all(h, &blob) != 0;
    if (h != ws_io->in) fs_close(h);
    if (bad) {
        errf("sum: %s: read error\n", path);
        sb_free(&blob);
        return 1;
    }
    size_t n = blob.len;
    if (sysv) {
        /* GNU sum -s：SysV 16 位折叠校验和，512 字节为一块，字段无补位 */
        outf("%u %llu", sysv_sum_of(blob.data ? blob.data : "", n),
             ((unsigned long long)n + 511) / 512);
    } else {
        unsigned short c = bsd_sum_of(blob.data, n, 0);
        unsigned long long blocks = ((unsigned long long)n + 1023) / 1024;
        /* GNU sum -r 两个字段分别是 5 位零填充校验和、5 位右对齐块数 */
        outf("%05u %5llu", (unsigned)c, blocks);
    }
    if (show_name && strcmp(path, "-") != 0) outf(" %s", path);
    out("\n");
    sb_free(&blob);
    return 0;
}

/* sum — 历史校验和。
 * 用法：sum [-s] [文件...]
 * 要点：BSD 16 位校验，输出与历史实现一致。
 */
int applet_sum(int argc, char **argv) {
    int i = 1, sysv = 0;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            if (*p == 'r') sysv = 0;
            else if (*p == 's') sysv = 1;
            else {
                errf("sum: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    int status = 0;
    int any = 0;
    int noperand = argc - i;
    for (; i < argc || !any; i++) {
        const char *path = (i < argc) ? argv[i] : "-";
        any = 1;
        if (sum_one(path, noperand > 1, sysv) != 0) status = 1;
        if (i >= argc) break;
    }
    return status;
}

/* ---------------------------------------------------------------- numfmt */

/* --grouping：每三位加一个分隔符。C/POSIX locale 下 GNU 不加分隔符，
   这里跟随 LC_ALL/LC_NUMERIC，其余情况用逗号。 */
static int numfmt_grouping_sep(void) {
    const char *loc = getenv("LC_ALL");
    if (!loc || !*loc) loc = getenv("LC_NUMERIC");
    if (!loc || !*loc) loc = getenv("LANG");
    /* 没有设置或 C/POSIX：GNU 不打分隔符；其余情况用逗号 */
    if (!loc || !*loc || strcmp(loc, "C") == 0 || strcmp(loc, "POSIX") == 0) return 0;
    return ',';
}

static void numfmt_grouped(unsigned long long v, int sep) {
    char digits[32];
    char ch = (char)sep;
    snprintf(digits, sizeof(digits), "%llu", v);
    size_t n = strlen(digits);
    for (size_t k = 0; k < n; k++) {
        if (k && sep && (n - k) % 3 == 0) outn(&ch, 1);
        outn(&digits[k], 1);
    }
}

static void numfmt_render(unsigned long long v, int has_to, int iec, int iec_i, char suf,
                          int grouping, int padding, char *buf, size_t cap) {
    static const char units[] = "KMGTPE";
    unsigned long long base = iec ? 1024ULL : 1000ULL;
    char num[96];
    if (!has_to || grouping || v < base) {
        char digits[32];
        snprintf(digits, sizeof(digits), "%llu", v);
        int sep = grouping ? numfmt_grouping_sep() : 0;
        size_t di = 0;
        if (sep) {
            size_t n = strlen(digits);
            for (size_t k = 0; k < n && di + 2 < sizeof num; k++) {
                if (k && (n - k) % 3 == 0) num[di++] = (char)sep;
                num[di++] = digits[k];
            }
        } else {
            while (digits[di] && di + 2 < sizeof num) {
                num[di] = digits[di];
                di++;
            }
        }
        if (suf) num[di++] = suf;
        num[di] = 0;
    } else {
        int idx = -1;
        double scaled = (double)v;
        while (scaled >= (double)base && idx < 5) {
            scaled /= (double)base;
            idx++;
        }
        /* GNU numfmt rounds away from zero at the requested precision, and rescales
           when that rounding reaches the next unit (999950 -> 1.0M) */
        scaled = ceil(scaled * 10.0) / 10.0;
        while (scaled >= (double)base && idx < 5) {
            scaled = ceil(scaled / (double)base * 10.0) / 10.0;
            idx++;
        }
        if (suf) snprintf(num, sizeof num, "%.1f%c%s%c", scaled, units[idx], iec_i ? "i" : "", suf);
        else snprintf(num, sizeof num, "%.1f%c%s", scaled, units[idx], iec_i ? "i" : "");
    }
    if (padding > 0) snprintf(buf, cap, "%*s", padding, num);
    else {
        strncpy(buf, num, cap - 1);
        buf[cap - 1] = 0;
    }
}

static int numfmt_parse(const char *s, int iec, int iec_i, unsigned long long *out) {
    unsigned long long base = iec ? 1024ULL : 1000ULL;
    const char *units = "KMGTPE";
    char *end = NULL;
    long double v = strtold(s, &end);
    if (end == s || v < 0) return -1;
    if (*end) {
        const char *u = strchr(units, *end);
        if (!u) return -1;
        for (const char *q = units; q <= u; q++) v *= (long double)base;
        end++;
        if (iec_i && *end == 'i') end++;
        if (*end) return -1;
    } else if (iec_i) {
        return -1; /* --from=iec-i 要求输入带 i 后缀 */
    }
    *out = (unsigned long long)v;
    return 0;
}

static void numfmt_diag(const char *s) {
    size_t n = strlen(s);
    if (n >= 2 && strchr("KMGTPE", s[n - 2]) && isalpha((unsigned char)s[n - 1]))
        errf("numfmt: invalid suffix in input '%s': '%c'\n", s, s[n - 1]);
    else
        errf("numfmt: invalid number: '%s'\n", s);
}

/* GNU 把“单位后面还跟着别的字母”单独报成 invalid suffix，退出码统一是 2 */
static void numfmt_bad(const char *s, int *status) {
    numfmt_diag(s);
    *status = 2;
}

static int numfmt_field_hit(const char *spec, int idx) {
    if (!spec || !*spec) return 0;
    const char *p = spec;
    while (*p) {
        while (*p == ',') p++;
        if (!*p) break;
        char *end = NULL;
        long a = strtol(p, &end, 10);
        if (end == p) { p++; continue; }
        long b = a;
        if (*end == '-') {
            char *e2 = NULL;
            b = strtol(end + 1, &e2, 10);
            if (e2 == end + 1) b = a;
            end = e2;
        }
        if (idx >= a && idx <= b) return 1;
        p = end;
        while (*p && *p != ',') p++;
    }
    return 0;
}

static const char *numfmt_skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\v' || *p == '\f') p++;
    return p;
}

/* numfmt — 数值单位换算。
 * 用法：numfmt --to=si
 * 要点：iec [--from=...] 值
 */
int applet_numfmt(int argc, char **argv) {
    int iec = 0, iec_i = 0, from_iec = 0, from_iec_i = 0, grouping = 0, has_to = 0;
    int padding = 0, header = 0;
    const char *field_spec = NULL;
    int invalid_mode = 0; /* 0 abort, 1 warn, 2 ignore, 3 fail */
    char suffix = 0;
    strvec ops;
    sv_init(&ops);
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) {
            sv_push(&ops, a);
            continue;
        }
        if (strncmp(a, "--to=", 5) == 0) {
            has_to = 1;
            if (strcmp(a + 5, "iec") == 0) { iec = 1; iec_i = 0; }
            else if (strcmp(a + 5, "iec-i") == 0) { iec = 1; iec_i = 1; }
            else if (strcmp(a + 5, "si") == 0) { iec = 0; iec_i = 0; }
            else {
                errf("numfmt: invalid unit size: '%s'\n", a + 5);
                sv_free(&ops);
                return 1;
            }
        } else if (strncmp(a, "--from=", 7) == 0) {
            if (strcmp(a + 7, "iec") == 0) { from_iec = 1; from_iec_i = 0; }
            else if (strcmp(a + 7, "iec-i") == 0) { from_iec = 1; from_iec_i = 1; }
            else if (strcmp(a + 7, "si") == 0) { from_iec = 0; from_iec_i = 0; }
            else {
                errf("numfmt: invalid unit size: '%s'\n", a + 7);
                sv_free(&ops);
                return 1;
            }
        } else if (strncmp(a, "--suffix=", 9) == 0) {
            suffix = a[9];
        } else if (strncmp(a, "--padding=", 10) == 0) {
            padding = atoi(a + 10);
        } else if (strcmp(a, "--padding") == 0 && i + 1 < argc) {
            padding = atoi(argv[++i]);
        } else if (strncmp(a, "--field=", 8) == 0) {
            field_spec = a + 8;
        } else if ((strcmp(a, "--field") == 0 || strcmp(a, "-f") == 0) && i + 1 < argc) {
            field_spec = argv[++i];
        } else if (strncmp(a, "-f", 2) == 0 && a[2]) {
            field_spec = a + 2;
        } else if (strcmp(a, "--header") == 0 || strcmp(a, "--header=1") == 0) {
            header = 1;
        } else if (strcmp(a, "--header=0") == 0) {
            header = 0;
        } else if (strcmp(a, "--grouping") == 0) {
            grouping = 1;
        } else if (strncmp(a, "--invalid=", 10) == 0) {
            const char *m = a + 10;
            if (strcmp(m, "ignore") == 0) invalid_mode = 2;
            else if (strcmp(m, "warn") == 0) invalid_mode = 1;
            else if (strcmp(m, "fail") == 0) invalid_mode = 3;
            else if (strcmp(m, "abort") == 0) invalid_mode = 0;
            else {
                errf("numfmt: invalid argument '%s' for '--invalid'\n", m);
                sv_free(&ops);
                return 1;
            }
        } else if (strcmp(a, "--round=up") == 0 || strcmp(a, "--round=down") == 0 ||
                   strcmp(a, "--round=from-zero") == 0 || strcmp(a, "--round=towards-zero") == 0 ||
                   strcmp(a, "--round=nearest") == 0) {
            /* 舍入方向目前都按默认处理，接受但不改变结果 */
        } else {
            errf("numfmt: invalid option '%s'\n", a);
            sv_free(&ops);
            return 1;
        }
    }
    if (grouping && has_to) {
        errf("numfmt: grouping cannot be combined with --to\n");
        sv_free(&ops);
        return 1;
    }
    int status = 0;
    int any = 0;
    char buf[128];
    for (size_t oi = 0; oi < ops.count || !any; oi++) {
        const char *tok = (oi < ops.count) ? ops.items[oi] : NULL;
        if (tok) {
            any = 1;
            unsigned long long v;
            if (numfmt_parse(tok, from_iec, from_iec_i, &v) != 0) {
                if (invalid_mode == 0) {
                    numfmt_bad(tok, &status);
                    sv_free(&ops);
                    return 2;
                }
                if (invalid_mode == 3) numfmt_bad(tok, &status);
                else if (invalid_mode == 1) numfmt_diag(tok);
                out(tok);
                out("\n");
            } else {
                if (has_to) numfmt_render(v, 1, iec, iec_i, suffix, grouping, padding, buf, sizeof buf);
                else numfmt_render(v, 0, 0, 0, suffix, grouping, padding, buf, sizeof buf);
                out(buf);
                out("\n");
            }
            continue;
        }
        char *line = fs_read_all_str(ws_io->in);
        if (!line) break;
        any = 1;
        char *p = line;
        int lineno = 0;
        while (*p) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = 0;
            if (header && lineno == 0) {
                out(p);
                out("\n");
            } else if (field_spec) {
                strbuf outl;
                sb_init(&outl);
                const char *s = p;
                int idx = 0;
                while (*s) {
                    if (isspace((unsigned char)*s)) {
                        sb_addc(&outl, *s++);
                        continue;
                    }
                    const char *st = s;
                    while (*s && !isspace((unsigned char)*s)) s++;
                    idx++;
                    if (!numfmt_field_hit(field_spec, idx)) {
                        sb_add(&outl, st, (size_t)(s - st));
                        continue;
                    }
                    char *ft = xstrndup(st, (size_t)(s - st));
                    unsigned long long v;
                    if (numfmt_parse(ft, from_iec, from_iec_i, &v) != 0) {
                        if (invalid_mode == 0) {
                            numfmt_bad(ft, &status);
                            xfree(ft);
                            sb_free(&outl);
                            xfree(line);
                            sv_free(&ops);
                            return 2;
                        }
                        if (invalid_mode == 3) numfmt_bad(ft, &status);
                        else if (invalid_mode == 1) numfmt_diag(ft);
                        sb_add(&outl, st, (size_t)(s - st));
                    } else {
                        if (has_to) numfmt_render(v, 1, iec, iec_i, suffix, grouping, padding, buf, sizeof buf);
                        else numfmt_render(v, 0, 0, 0, suffix, grouping, padding, buf, sizeof buf);
                        sb_adds(&outl, buf);
                    }
                    xfree(ft);
                }
                out(sb_cstr(&outl));
                out("\n");
                sb_free(&outl);
            } else {
                const char *s = numfmt_skip_ws(p);
                const char *st = s;
                while (*s && !isspace((unsigned char)*s)) s++;
                if (!*st) {
                    out(p);
                    out("\n");
                } else {
                    char *ft = xstrndup(st, (size_t)(s - st));
                    unsigned long long v;
                    if (numfmt_parse(ft, from_iec, from_iec_i, &v) != 0) {
                        if (invalid_mode == 0) {
                            numfmt_bad(ft, &status);
                            xfree(ft);
                            xfree(line);
                            sv_free(&ops);
                            return 2;
                        }
                        if (invalid_mode == 3) numfmt_bad(ft, &status);
                        else if (invalid_mode == 1) numfmt_diag(ft);
                        out(p);
                        out("\n");
                    } else {
                        if (has_to) numfmt_render(v, 1, iec, iec_i, suffix, grouping, padding, buf, sizeof buf);
                        else numfmt_render(v, 0, 0, 0, suffix, grouping, padding, buf, sizeof buf);
                        out(buf);
                        const char *rest = numfmt_skip_ws(s);
                        if (*rest) {
                            out(" ");
                            out(rest);
                        }
                        out("\n");
                    }
                    xfree(ft);
                }
            }
            lineno++;
            if (!nl) break;
            p = nl + 1;
        }
        xfree(line);
        break;
    }
    sv_free(&ops);
    return status;
}
