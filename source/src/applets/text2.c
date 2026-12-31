/* ============================================================================
 * text2.c — 文本变换与排序类 applet
 *
 * 包含：cut、dos2unix、expand、fold、nl、rev、sort、split、strings、tac、
 *       tr、unexpand、uniq、unix2dos。
 *
 * 注意点
 *   - sort 的 -n/-h/-M/-V/-k/-t/-s/-u 共用一套键提取与比较器；稳定排序
 *     在相等键上按输入序号定序；
 *   - tr 的字符类与区间在字节层展开，UTF-8 多字节字符按字节处理；
 *   - dos2unix/unix2dos 只改行尾，不碰其他字节，二进制文件需用户自己判断；
 *   - split 的后缀长度与 -a/-b/-l 组合按 GNU 规则推导。
 * ==========================================================================*/
#include "shell.h"
#include <ctype.h>

/* ------------------------------------------------------------------ sort */

#define SORT_MAX_KEYS 64

/* 每个 -k 键各自保存起止字段与键级修饰符（n/r/f/M/V/h/b），多个 -k 按顺序组成
   主键、次键……；全局选项（-n/-r/...）对所有键生效。 */
typedef struct {
    int start, end;
    int start_char, end_char; /* 字段内字符偏移（1 起；0 表示未指定） */
    int has_mods; /* 显式写了键修饰符时覆盖全部全局排序选项，与 GNU 一致 */
    int numeric, general, reverse, fold, human, month, version, ignore_blanks;
} sortkey;

typedef struct {
    char *line;
    char **keys;
    double *nums;
    unsigned char *gclass; /* -g：0=解析失败 1=NaN 2=数值 */
    size_t idx; /* -s：相等的行保持输入顺序 */
} sortrec;

static int sort_numeric, sort_general, sort_reverse, sort_fold, sort_human, sort_stable;
static int sort_month, sort_version, sort_zero, sort_ignore_blanks;
static sortkey sort_keys[SORT_MAX_KEYS];
static int sort_nkeys;
static char sort_sep;
static int sort_has_sep;

/* -h：带 K/M/G/T/P/E 单位的数值，与 sort -n 共用比较路径 */
static double human_value(const char *s) {
    char *end = NULL;
    double v = strtod(s, &end);
    if (end && *end) {
        switch (toupper((unsigned char)*end)) {
        case 'K': v *= 1024.0; break;
        case 'M': v *= 1024.0 * 1024.0; break;
        case 'G': v *= 1024.0 * 1024.0 * 1024.0; break;
        case 'T': v *= 1024.0 * 1024.0 * 1024.0 * 1024.0; break;
        case 'P': v *= 1024.0 * 1024.0 * 1024.0 * 1024.0 * 1024.0; break;
        case 'E': v *= 1024.0 * 1024.0 * 1024.0 * 1024.0 * 1024.0 * 1024.0; break;
        default: break;
        }
    }
    return v;
}

/* NUL 分隔的行（sort -z） */
static void split_nul(const char *data, size_t len, strvec *out) {
    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || data[i] == '\0') {
            if (i > start) sv_push_own(out, xstrndup(data + start, i - start));
            start = i + 1;
        }
    }
}

/* 找到字段 field 的起止指针（默认空白分隔时字段是非空白 token）。 */
static void sort_field_bounds(const char *line, int field, const char **fs, const char **fe) {
    const char *end = line + strlen(line);
    const char *p = line;
    if (field < 1) { *fs = *fe = end; return; }
    if (sort_has_sep) {
        if (sort_sep == '\0') {
            if (field == 1) { *fs = line; *fe = end; }
            else { *fs = *fe = end; }
            return;
        }
        for (int f = 1; f < field; f++) {
            const char *sep = strchr(p, sort_sep);
            if (!sep) { *fs = *fe = end; return; }
            p = sep + 1;
        }
        *fs = p;
        const char *sep = strchr(p, sort_sep);
        *fe = sep ? sep : end;
    } else {
        /* GNU 默认空白分隔：字段包含前导空白；字段间以非空白→空白为界，
           行尾剩余的空白段本身也算下一个字段（与 sort --debug 一致）。 */
        for (int f = 1; f < field; f++) {
            if (!*p) { *fs = *fe = end; return; }
            while (*p && isspace((unsigned char)*p)) p++;
            while (*p && !isspace((unsigned char)*p)) p++;
        }
        if (!*p) { *fs = *fe = end; return; }
        *fs = p;
        while (*p && isspace((unsigned char)*p)) p++;
        while (*p && !isspace((unsigned char)*p)) p++;
        *fe = p;
    }
}

/* field selection for -k, honouring -t, character offsets and -b */
static char *sort_key_dup_for(const char *line, const sortkey *k) {
    int ignore = k->has_mods ? k->ignore_blanks : sort_ignore_blanks;
    int start = k->start > 0 ? k->start : 1;
    int sc = k->start_char > 0 ? k->start_char : 1;
    const char *line_end = line + strlen(line);
    if (start <= 1 && k->end == 0 && sc <= 1) {
        const char *s = line;
        if (ignore && !sort_has_sep)
            while (*s && isspace((unsigned char)*s)) s++;
        return xstrdup(s);
    }
    const char *sf, *se;
    sort_field_bounds(line, start, &sf, &se);
    (void)se;
    const char *ks;
    if (sc > 1) {
        /* GNU 的字符偏移不截断在字段末尾：越界后继续沿整行数到分隔符/后续字段 */
        const char *p = sf + (size_t)(sc - 1);
        ks = p < line_end ? p : line_end;
    } else {
        ks = sf;
    }
    const char *ke;
    if (k->end > 0) {
        const char *ef, *ee;
        sort_field_bounds(line, k->end, &ef, &ee);
        if (k->end_char > 0) {
            const char *p = ef + (size_t)k->end_char;
            ke = p < line_end ? p : line_end;
        } else {
            ke = ee;
        }
    } else {
        ke = line_end;
    }
    if (ke < ks) ke = ks;
    if (ignore && !sort_has_sep)
        while (ks < ke && isspace((unsigned char)*ks)) ks++;
    return xstrndup(ks, (size_t)(ke - ks));
}

/* -M：把月份缩写换成 1..12，认不出的当 0（排在前面，与 GNU 一致） */
static int month_value(const char *s) {
    static const char *mn = "janfebmaraprmayjunjulaugsepoctnovdec";
    while (*s && isspace((unsigned char)*s)) s++;
    for (int m = 0; m < 12; m++) {
        if (tolower((unsigned char)s[0]) == mn[m * 3] &&
            tolower((unsigned char)s[1]) == mn[m * 3 + 1] &&
            tolower((unsigned char)s[2]) == mn[m * 3 + 2])
            return m + 1;
    }
    return 0;
}

/* -V：按“数字段按数值、其余按字节”的分块比较（gnulib filevercmp 的简化版） */
static int version_cmp(const char *a, const char *b) {
    while (*a && *b) {
        if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            const char *ae = a, *be = b;
            while (isdigit((unsigned char)*ae)) ae++;
            while (isdigit((unsigned char)*be)) be++;
            const char *as = a, *bs = b;
            while (as < ae - 1 && *as == '0') as++;
            while (bs < be - 1 && *bs == '0') bs++;
            size_t alen = (size_t)(ae - as), blen = (size_t)(be - bs);
            if (alen != blen) return alen < blen ? -1 : 1;
            int digits = memcmp(as, bs, alen);
            if (digits != 0) return digits < 0 ? -1 : 1;
            a = ae;
            b = be;
            continue;
        }
        if (*a != *b) return (unsigned char)*a < (unsigned char)*b ? -1 : 1;
        a++;
        b++;
    }
    if (*a) return 1;
    if (*b) return -1;
    return 0;
}

static unsigned char general_value(const char *s, double *out) {
    char *end = NULL;
    double v = strtod(s, &end);
    if (!end || end == s) { *out = 0; return 0; }
    if (v != v) { *out = 0; return 1; }
    *out = v;
    return 2;
}

/* GNU sort -n：按十进制前缀比较任意精度数值；不认前导 '+'、指数、inf/NaN
   （这些都按数值 0 处理），尾随字符忽略。 */
typedef struct {
    const char *ip, *fp;
    size_t il, fl;
    int neg;
} sort_num_parts;

static void sort_num_parse(const char *s, sort_num_parts *n) {
    memset(n, 0, sizeof(*n));
    const char *p = s ? s : "";
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p == '-') { n->neg = 1; p++; }
    while (*p == '0') p++;
    const char *isig = p;
    while (isdigit((unsigned char)*p)) p++;
    n->ip = isig;
    n->il = (size_t)(p - isig);
    if (*p == '.') {
        p++;
        n->fp = p;
        while (isdigit((unsigned char)*p)) p++;
        n->fl = (size_t)(p - n->fp);
        while (n->fl > 0 && n->fp[n->fl - 1] == '0') n->fl--;
    }
    if (n->il == 0 && n->fl == 0) n->neg = 0;
}

static int sort_num_abs_cmp(const sort_num_parts *a, const sort_num_parts *b) {
    if (a->il != b->il) return a->il < b->il ? -1 : 1;
    if (a->il) {
        int c = memcmp(a->ip, b->ip, a->il);
        if (c != 0) return c < 0 ? -1 : 1;
    }
    size_t n = a->fl > b->fl ? a->fl : b->fl;
    for (size_t k = 0; k < n; k++) {
        char ca = k < a->fl ? a->fp[k] : '0';
        char cb = k < b->fl ? b->fp[k] : '0';
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    return 0;
}

static int sort_numcmp_n(const char *a, const char *b) {
    sort_num_parts x, y;
    sort_num_parse(a, &x);
    sort_num_parse(b, &y);
    if (x.neg != y.neg) return x.neg ? -1 : 1;
    int r = sort_num_abs_cmp(&x, &y);
    return x.neg ? -r : r;
}

static int sort_key_cmp_at(const sortrec *x, const sortrec *y, int ki) {
    const sortkey *k = &sort_keys[ki];
    const char *ka = x->keys[ki], *kb = y->keys[ki];
    /* GNU：键上出现任意修饰符时，该键只用键自己的选项，不继承全局 -n/-r/...；
       没有修饰符的键才继承全局选项。 */
    int numeric = k->has_mods ? k->numeric : sort_numeric;
    int general = k->has_mods ? k->general : sort_general;
    int human = k->has_mods ? k->human : sort_human;
    int month = k->has_mods ? k->month : sort_month;
    int version = k->has_mods ? k->version : sort_version;
    int fold = k->has_mods ? k->fold : sort_fold;
    int reverse = k->has_mods ? k->reverse : sort_reverse;
    int r;
    if (month) {
        int mx = month_value(ka), my = month_value(kb);
        r = (mx < my) ? -1 : (mx > my ? 1 : 0);
    } else if (version) {
        r = version_cmp(ka, kb);
    } else if (numeric || human) {
        if (human) {
            double dx = x->nums[ki], dy = y->nums[ki];
            r = (dx < dy) ? -1 : (dx > dy ? 1 : 0);
        } else if (general) {
            unsigned char cx = x->gclass[ki], cy = y->gclass[ki];
            if (cx != cy) r = cx < cy ? -1 : 1;
            else if (cx < 2) r = 0;
            else {
                double dx = x->nums[ki], dy = y->nums[ki];
                r = (dx < dy) ? -1 : (dx > dy ? 1 : 0);
            }
        } else {
            r = sort_numcmp_n(ka, kb);
        }
    } else if (fold) {
        r = ws_strcasecmp(ka, kb);
    } else {
        r = strcmp(ka, kb);
    }
    return reverse ? -r : r;
}

/* 比较全部键；全局 -r 已在每个继承全局选项的键上生效 */
static int sort_keys_cmp(const sortrec *x, const sortrec *y) {
    for (int ki = 0; ki < sort_nkeys; ki++) {
        int r = sort_key_cmp_at(x, y, ki);
        if (r) return r;
    }
    return 0;
}

static int rec_cmp(const void *a, const void *b) {
    const sortrec *x = (const sortrec *)a, *y = (const sortrec *)b;
    int r = sort_keys_cmp(x, y);
    if (r == 0) {
        if (sort_stable) return x->idx < y->idx ? -1 : (x->idx > y->idx ? 1 : 0);
        /* last-resort tiebreak on the whole line, and -r reverses that too, which is
           why `sort -nr` puts b before a instead of keeping input order */
        r = strcmp(x->line, y->line);
        if (sort_reverse) r = -r;
    }
    return r;
}

static int sort_apply_mod_char(sortkey *k, char c) {
    switch (c) {
    case 'n': k->numeric = 1; k->has_mods = 1; return 0;
    case 'g': k->numeric = 1; k->general = 1; k->has_mods = 1; return 0;
    case 'r': k->reverse = 1; k->has_mods = 1; return 0;
    case 'f': k->fold = 1; k->has_mods = 1; return 0;
    case 'M': k->month = 1; k->has_mods = 1; return 0;
    case 'V': k->version = 1; k->has_mods = 1; return 0;
    case 'h': k->human = 1; k->has_mods = 1; return 0;
    case 'b': k->ignore_blanks = 1; k->has_mods = 1; return 0;
    case 'd': case 'i': return 0; /* accepted and ignored like before */
    default: return -1;
    }
}


/* 已废弃的零基键语法 +F[.C][修饰符] [-G[.D][修饰符]]：
   GNU sort 仍接受，等价于 -k (F+1)[.(C+1)],G[.D]。
   字段号为零基，起始字符偏移加 1 后与 -k 的列号一致，结束字符偏移直接作为
   -k 的结束列号（两者都是“计入该字符为止”）。修饰符与 -k 共用一张表。 */
static int sort_old_mod_ok(char c) {
    return c=='n'||c=='g'||c=='r'||c=='f'||c=='M'||c=='V'||c=='h'||c=='b'||c=='d'||c=='i';
}

static int sort_old_pos_parse(const char *s, int is_start, int *field, int *ch, int *has_ch, const char **mods) {
    if (!s || s[0] != (is_start ? '+' : '-') || !isdigit((unsigned char)s[1])) return 0;
    const char *p = s + 1;
    char *endp = NULL;
    long f = strtol(p, &endp, 10);
    if (f < 0 || f > 1000000000L) return 0;
    p = endp;
    *field = (int)f;
    *has_ch = 0;
    *ch = 0;
    if (*p == '.') {
        p++;
        if (!isdigit((unsigned char)*p)) return 0;
        long c = strtol(p, &endp, 10);
        if (c < 0 || c > 1000000000L) return 0;
        p = endp;
        *has_ch = 1;
        *ch = (int)c;
    }
    for (const char *q = p; *q; q++) if (!sort_old_mod_ok(*q)) return 0;
    *mods = p;
    return 1;
}

static int sort_parse_old_key(const char *plus, const char *minus) {
    if (sort_nkeys >= SORT_MAX_KEYS) {
        errf("sort: too many keys\n");
        return -1;
    }
    int sf = 0, sc = 0, shc = 0, ef = 0, ec = 0, ehc = 0;
    const char *smods = NULL, *emods = NULL;
    if (!sort_old_pos_parse(plus, 1, &sf, &sc, &shc, &smods)) {
        errf("sort: invalid field specification '%s'\n", plus);
        return -1;
    }
    if (minus && !sort_old_pos_parse(minus, 0, &ef, &ec, &ehc, &emods)) {
        errf("sort: invalid field specification '%s'\n", minus);
        return -1;
    }
    sortkey *k = &sort_keys[sort_nkeys];
    memset(k, 0, sizeof(*k));
    k->start = sf + 1;
    k->start_char = shc ? sc + 1 : 0;
    if (minus) {
        k->end = ef;
        k->end_char = ehc ? ec : 0;
    }
    for (const char *q = smods; q && *q; q++) {
        if (sort_apply_mod_char(k, *q) < 0) {
            errf("sort: invalid ordering option: '%s'\n", q);
            return -1;
        }
    }
    for (const char *q = emods; q && *q; q++) {
        if (sort_apply_mod_char(k, *q) < 0) {
            errf("sort: invalid ordering option: '%s'\n", q);
            return -1;
        }
    }
    sort_nkeys++;
    return 0;
}

static int sort_parse_key(const char *spec) {
    if (sort_nkeys >= SORT_MAX_KEYS) {
        errf("sort: too many keys\n");
        return -1;
    }
    sortkey *k = &sort_keys[sort_nkeys];
    memset(k, 0, sizeof(*k));
    const char *p = spec;
    if (!isdigit((unsigned char)*p)) {
        errf("sort: invalid number at field start: invalid count at start of '%s'\n", spec);
        return -1;
    }
    char *endp = NULL;
    long v = strtol(p, &endp, 10);
    if (v == 0) {
        errf("sort: field number is zero: invalid field specification '%s'\n", spec);
        return -1;
    }
    if (v < 0 || v > 1000000000L) {
        errf("sort: invalid field specification '%s'\n", spec);
        return -1;
    }
    k->start = (int)v;
    p = endp;
    if (*p == '.') {
        p++;
        if (!isdigit((unsigned char)*p)) {
            errf("sort: invalid character offset: invalid field specification '%s'\n", spec);
            return -1;
        }
        long c = strtol(p, &endp, 10);
        p = endp;
        if (c == 0) {
            errf("sort: character offset is zero: invalid field specification '%s'\n", spec);
            return -1;
        }
        k->start_char = (int)c;
    }
    while (*p && *p != ',') {
        if (sort_apply_mod_char(k, *p) < 0) {
            errf("sort: invalid ordering option: '%s'\n", p);
            return -1;
        }
        p++;
    }
    if (*p == ',') {
        p++;
        if (!isdigit((unsigned char)*p)) {
            errf("sort: invalid number after ',': invalid count at start of '%s'\n", p);
            return -1;
        }
        long f = strtol(p, &endp, 10);
        p = endp;
        if (f == 0) {
            errf("sort: field number is zero: invalid field specification '%s'\n", spec);
            return -1;
        }
        if (f < 0 || f > 1000000000L) {
            errf("sort: invalid field specification '%s'\n", spec);
            return -1;
        }
        k->end = (int)f;
        if (*p == '.') {
            p++;
            if (!isdigit((unsigned char)*p)) {
                errf("sort: invalid character offset: invalid field specification '%s'\n", spec);
                return -1;
            }
            long c = strtol(p, &endp, 10);
            p = endp;
            if (c == 0) {
                errf("sort: character offset is zero: invalid field specification '%s'\n", spec);
                return -1;
            }
            k->end_char = (int)c;
        }
        while (*p) {
            if (sort_apply_mod_char(k, *p) < 0) {
                errf("sort: invalid ordering option: '%s'\n", p);
                return -1;
            }
            p++;
        }
    }
    sort_nkeys++;
    return 0;
}

static int sort_set_sep(const char *v) {
    if (strcmp(v, "\\0") == 0) {
        sort_sep = '\0';
        sort_has_sep = 1;
        return 0;
    }
    if (!v[0]) {
        errf("sort: empty tab\n");
        return -1;
    }
    if (v[1]) {
        errf("sort: multi-character tab '%s'\n", v);
        return -1;
    }
    sort_sep = v[0];
    sort_has_sep = 1;
    return 0;
}

/* sort — 排序。
 * 用法：sort [-nrh] [-k 键] [-t 分隔符] [文件...]
 * 要点：稳定排序，相等键保持输入顺序。
 */
int applet_sort(int argc, char **argv) {
    sort_numeric = sort_general = sort_reverse = sort_fold = sort_human = 0;
    sort_nkeys = 0;
    memset(sort_keys, 0, sizeof(sort_keys));
    sort_sep = 0;
    sort_has_sep = 0;
    int unique = 0, check = 0, check_quiet = 0;
    sort_month = sort_version = sort_zero = 0;
    sort_stable = 0;
    sort_ignore_blanks = 0;
    const char *outfile = NULL;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] == '+') {
            int tf = 0, tc = 0, thc = 0; const char *tm = NULL;
            if (sort_old_pos_parse(argv[i], 1, &tf, &tc, &thc, &tm)) {
                const char *plusArg = argv[i];
                const char *minus = NULL;
                if (i + 1 < argc) {
                    int ef = 0, ec = 0, ehc = 0; const char *em = NULL;
                    if (sort_old_pos_parse(argv[i + 1], 0, &ef, &ec, &ehc, &em)) {
                        minus = argv[++i];
                    }
                }
                if (sort_parse_old_key(plusArg, minus) < 0) return 2;
                continue;
            }
        }
        if (argv[i][0] != '-' || !argv[i][1]) break;        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        if (strcmp(argv[i], "-k") == 0) {
            if (i + 1 >= argc) {
                errf("sort: option requires an argument -- 'k'\n");
                return 2;
            }
            if (sort_parse_key(argv[++i]) < 0) return 2;
            continue;
        }
        if (strcmp(argv[i], "-t") == 0) {
            if (i + 1 >= argc) {
                errf("sort: option requires an argument -- 't'\n");
                return 2;
            }
            if (sort_set_sep(argv[++i]) < 0) return 2;
            continue;
        }
        if (strcmp(argv[i], "-o") == 0) {
            if (i + 1 >= argc) {
                errf("sort: option requires an argument -- 'o'\n");
                return 2;
            }
            outfile = argv[++i];
            continue;
        }
        if (strncmp(argv[i], "-t", 2) == 0 && argv[i][2]) {
            if (sort_set_sep(argv[i] + 2) < 0) return 2;
            continue;
        }
        if (strncmp(argv[i], "-k", 2) == 0 && argv[i][2]) {
            if (sort_parse_key(argv[i] + 2) < 0) return 2;
            continue;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 'n': sort_numeric = 1; break;
            case 'g': sort_numeric = 1; sort_general = 1; break;
            case 'r': sort_reverse = 1; break;
            case 'u': unique = 1; break;
            case 'f': sort_fold = 1; break;
            case 'b': sort_ignore_blanks = 1; break;
            case 'h': sort_human = 1; break;
            case 'M': sort_month = 1; break;
            case 'V': sort_version = 1; break;
            case 'z': sort_zero = 1; break;
            case 's': sort_stable = 1; break;
            case 'm': sort_stable = 1; break; /* 归并排序；拼接后的稳定排序对有序输入等价 */
            case 'c': check = 1; break;
            case 'C': check = check_quiet = 1; break;
            default:
                errf("sort: invalid option -- '%c'\n", *p);
                return 2;
            }
        }
    }
    if (sort_nkeys == 0) {
        sort_keys[0].start = 1;
        sort_keys[0].end = 0;
        sort_nkeys = 1;
    }
    int first_operand = i;
    if (check && outfile) {
        errf("sort: options '-co' are incompatible\n");
        return 2;
    }
    if (check && argc - i > 1) {
        errf("sort: extra operand '%s' not allowed with -c\n", argv[i + 1]);
        return 2;
    }
    int status = 0;
    strvec all;
    sv_init(&all);
    if (i >= argc) {
        strbuf sb;
        sb_init(&sb);
        read_stdin_all(&sb);
        if (sort_zero) split_nul(sb.data ? sb.data : "", sb.len, &all);
        else split_lines(sb.data ? sb.data : "", sb.len, &all);
        sb_free(&sb);
    } else {
        for (; i < argc; i++) {
            HANDLE h;
            if (fs_open_read(argv[i], &h) < 0) {
                errf("sort: cannot read: %s: %s\n", argv[i], ws_strerror());
                sv_free(&all);
                return 2;
            }
            strbuf sb;
            sb_init(&sb);
            if (fs_read_all(h, &sb) < 0) {
                errf("sort: cannot read %s: %s\n", argv[i], ws_strerror());
                if (h != ws_io->in) fs_close(h);
                sb_free(&sb);
                sv_free(&all);
                return 2;
            }
            if (h != ws_io->in) fs_close(h);
            strvec part;
            sv_init(&part);
            if (sort_zero) split_nul(sb.data ? sb.data : "", sb.len, &part);
            else split_lines(sb.data ? sb.data : "", sb.len, &part);
            for (size_t k = 0; k < part.count; k++) sv_push(&all, part.items[k]);
            sv_free(&part);
            sb_free(&sb);
        }
    }
    size_t n = all.count;
    sortrec *recs = (sortrec *)xcalloc(n ? n : 1, sizeof(sortrec));
    for (size_t k = 0; k < n; k++) {
        recs[k].line = xstrdup(all.items[k]);
        recs[k].idx = k;
        recs[k].keys = (char **)xcalloc((size_t)sort_nkeys, sizeof(char *));
        recs[k].nums = (double *)xcalloc((size_t)sort_nkeys, sizeof(double));
        recs[k].gclass = (unsigned char *)xcalloc((size_t)sort_nkeys, sizeof(unsigned char));
        for (int ki = 0; ki < sort_nkeys; ki++) {
            recs[k].keys[ki] = sort_key_dup_for(all.items[k], &sort_keys[ki]);
            int human = sort_keys[ki].has_mods ? sort_keys[ki].human : sort_human;
            int general = sort_keys[ki].has_mods ? sort_keys[ki].general : sort_general;
            if (human) recs[k].nums[ki] = human_value(recs[k].keys[ki]);
            else if (general) recs[k].gclass[ki] = general_value(recs[k].keys[ki], &recs[k].nums[ki]);
            else recs[k].nums[ki] = strtod(recs[k].keys[ki], NULL);
        }
    }
    /* GNU sort -u 会跳过 last-resort 比较，等价于对相等的键保持输入顺序 */
    if (unique) sort_stable = 1;
    if (check) {
        const char *src = (first_operand < argc) ? argv[first_operand] : "-";
        for (size_t k = 1; k < n; k++) {
            if (rec_cmp(&recs[k - 1], &recs[k]) > 0) {
                if (!check_quiet) errf("sort: %s:%zu: disorder: %s\n", src, k + 1, recs[k].line);
                for (size_t q = 0; q < n; q++) {
                    xfree(recs[q].line);
                    for (int ki = 0; ki < sort_nkeys; ki++) xfree(recs[q].keys[ki]);
                    xfree(recs[q].keys);
                    xfree(recs[q].nums);
                    xfree(recs[q].gclass);
                }
                xfree(recs);
                sv_free(&all);
                return 1;
            }
        }
        for (size_t q = 0; q < n; q++) {
            xfree(recs[q].line);
            for (int ki = 0; ki < sort_nkeys; ki++) xfree(recs[q].keys[ki]);
            xfree(recs[q].keys);
            xfree(recs[q].nums);
                    xfree(recs[q].gclass);
        }
        xfree(recs);
        sv_free(&all);
        return 0;
    }
    qsort(recs, n, sizeof(sortrec), rec_cmp);
    strbuf outbuf;
    sb_init(&outbuf);
    for (size_t k = 0; k < n; k++) {
        if (unique && k > 0 && sort_keys_cmp(&recs[k], &recs[k - 1]) == 0) continue;
        sb_adds(&outbuf, recs[k].line);
        sb_addc(&outbuf, sort_zero ? '\0' : '\n');
    }
    if (outfile) {
        if (xwrite_str(outfile, outbuf.data ? outbuf.data : "", outbuf.len, 0) < 0) {
            errf("sort: cannot write %s: %s\n", outfile, ws_strerror());
            status = 2;
        }
    } else {
        io_write(ws_io, 0, outbuf.data ? outbuf.data : "", outbuf.len);
    }
    sb_free(&outbuf);
    for (size_t k = 0; k < n; k++) {
        xfree(recs[k].line);
        for (int ki = 0; ki < sort_nkeys; ki++) xfree(recs[k].keys[ki]);
        xfree(recs[k].keys);
        xfree(recs[k].nums);
                    xfree(recs[k].gclass);
    }
    xfree(recs);
    sv_free(&all);
    return status;
}

/* ------------------------------------------------------------------ uniq */

static const char *uniq_key(const char *line, int skip_fields, int skip_chars) {
    const char *key = line;
    for (int f = 0; f < skip_fields && *key; f++) {
        while (*key && !isspace((unsigned char)*key)) key++;
        while (*key && isspace((unsigned char)*key)) key++;
    }
    /* 跳过的字符数超过或等于长度时，比较键就是空串（-s1 对单字符行） */
    size_t klen = strlen(key);
    key += (size_t)skip_chars < klen ? (size_t)skip_chars : klen;
    return key;
}

/* uniq — 相邻重复行去重。
 * 用法：uniq [-c] [-d] [-u] [文件...]
 * 要点：只处理相邻重复，非全局去重。
 */
static void uniq_split_delim(const char *data, size_t len, char delim, strvec *out) {
    size_t start = 0;
    for (size_t i = 0; i < len; i++) {
        if (data[i] == delim) {
            sv_push_own(out, xstrndup(data + start, i - start));
            start = i + 1;
        }
    }
    if (start < len) sv_push_own(out, xstrndup(data + start, len - start));
}

static int uniq_equal(const char *a, const char *b, int skip_fields, int skip_chars,
                      int width, int width_set, int icase) {
    const char *ka = uniq_key(a, skip_fields, skip_chars);
    const char *kb = uniq_key(b, skip_fields, skip_chars);
    if (width_set) {
        if (width == 0) return 1; /* -w0 compares zero characters: all keys equal */
        if (icase) return ws_strncasecmp(ka, kb, (size_t)width) == 0;
        return strncmp(ka, kb, (size_t)width) == 0;
    }
    return icase ? ws_strcasecmp(ka, kb) == 0 : strcmp(ka, kb) == 0;
}

/* Read one NUL-delimited record. Unlike text_reader_line this does not strip
   trailing CR bytes, because with -z CR is ordinary data. */
static int uniq_read_nul(text_reader *r, strbuf *line) {
    sb_reset(line);
    for (;;) {
        size_t avail = r->len - r->pos;
        if (avail) {
            const char *start = r->buf + r->pos;
            const char *z = (const char *)memchr(start, '\0', avail);
            if (z) {
                sb_add(line, start, (size_t)(z - start));
                r->pos += (size_t)(z - start) + 1;
                return 1;
            }
            sb_add(line, start, avail);
            r->pos = r->len = 0;
        }
        if (r->eof) return line->len ? 1 : 0;
        size_t got = 0;
        int rc = fs_read_chunk(r->h, r->buf, sizeof r->buf, &got);
        if (rc < 0) return -1;
        if (rc == 0) { r->eof = 1; continue; }
        r->len = got;
        r->pos = 0;
    }
}

static int uniq_read_record(text_reader *r, int zero, strbuf *line) {
    if (zero) return uniq_read_nul(r, line);
    int had = 0;
    return text_reader_line(r, line, &had);
}

typedef struct {
    HANDLE file;
    int is_file;
    int broken;
} uniq_sink;

static int uniq_sink_write(uniq_sink *s, const char *data, size_t len) {
    if (!len) return 0;
    if (s->is_file) {
        if (fs_write_all(s->file, data, len) < 0) { s->broken = 1; return -1; }
        return 0;
    }
    io_write(ws_io, 0, data, len);
    if (ws_pipe_broken()) { s->broken = 1; return -1; }
    return 0;
}

static int uniq_emit_line(uniq_sink *s, const char *line, size_t count,
                          int count_flag, char eol) {
    strbuf b;
    sb_init(&b);
    if (count_flag) sb_printf(&b, "%7zu ", count);
    sb_adds(&b, line ? line : "");
    sb_addc(&b, eol);
    int rc = uniq_sink_write(s, b.data ? b.data : "", b.len);
    sb_free(&b);
    return rc;
}

int applet_uniq(int argc, char **argv) {
    int count = 0, only_dup = 0, only_uniq = 0, icase = 0;
    int all_dup = 0, zero = 0;
    int skip_fields = 0, skip_chars = 0, width = 0, width_set = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) { i++; break; }
        if (strcmp(argv[i], "--count") == 0) { count = 1; continue; }
        if (strcmp(argv[i], "--repeated") == 0) { only_dup = 1; continue; }
        if (strcmp(argv[i], "--all-repeated") == 0) { all_dup = 1; continue; }
        if (strcmp(argv[i], "--unique") == 0) { only_uniq = 1; continue; }
        if (strcmp(argv[i], "--ignore-case") == 0) { icase = 1; continue; }
        if (strcmp(argv[i], "--zero-terminated") == 0) { zero = 1; continue; }
        if (strcmp(argv[i], "--skip-fields") == 0 || strcmp(argv[i], "--skip-chars") == 0 ||
            strcmp(argv[i], "--check-chars") == 0) {
            int kind = strcmp(argv[i], "--skip-fields") == 0 ? 'f'
                     : strcmp(argv[i], "--skip-chars") == 0 ? 's' : 'w';
            if (i + 1 >= argc) {
                errf("uniq: option '%s' requires an argument\n", argv[i]);
                return 1;
            }
            const char *v = argv[++i];
            if (kind == 'f') skip_fields = atoi(v);
            else if (kind == 's') skip_chars = atoi(v);
            else { width = atoi(v); width_set = 1; }
            continue;
        }
        if (strncmp(argv[i], "--skip-fields=", 14) == 0) { skip_fields = atoi(argv[i] + 14); continue; }
        if (strncmp(argv[i], "--skip-chars=", 13) == 0) { skip_chars = atoi(argv[i] + 13); continue; }
        if (strncmp(argv[i], "--check-chars=", 14) == 0) { width = atoi(argv[i] + 14); width_set = 1; continue; }
        if (argv[i][0] == '-' && argv[i][1] == '-') {
            errf("uniq: unrecognized option '%s'\n", argv[i]);
            return 1;
        }
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strncmp(argv[i], "-f", 2) == 0) {
            const char *v = argv[i][2] ? argv[i] + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("uniq: option requires an argument -- 'f'\n");
                return 1;
            }
            skip_fields = atoi(v);
            continue;
        }
        if (strncmp(argv[i], "-s", 2) == 0) {
            const char *v = argv[i][2] ? argv[i] + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("uniq: option requires an argument -- 's'\n");
                return 1;
            }
            skip_chars = atoi(v);
            continue;
        }
        if (strncmp(argv[i], "-w", 2) == 0) {
            const char *v = argv[i][2] ? argv[i] + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("uniq: option requires an argument -- 'w'\n");
                return 1;
            }
            width = atoi(v);
            width_set = 1;
            continue;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 'c': count = 1; break;
            case 'd': only_dup = 1; break;
            case 'D': all_dup = 1; break;
            case 'u': only_uniq = 1; break;
            case 'i': icase = 1; break;
            case 'z': zero = 1; break;
            default:
                errf("uniq: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    const char *infile = (i < argc) ? argv[i] : "-";
    const char *outfile = (i + 1 < argc) ? argv[i + 1] : NULL;
    HANDLE h;
    if (fs_open_read(infile, &h) < 0) {
        errf("uniq: %s: %s\n", infile, ws_strerror());
        return 1;
    }
    uniq_sink sink;
    memset(&sink, 0, sizeof(sink));
    if (outfile) {
        if (fs_open_write(outfile, 0, &sink.file) < 0) {
            errf("uniq: %s: %s\n", outfile, ws_strerror());
            if (h != ws_io->in) fs_close(h);
            return 1;
        }
        sink.is_file = 1;
    }
    char eol = zero ? '\0' : '\n';
    text_reader r;
    text_reader_init(&r, h);
    strbuf prev, cur;
    sb_init(&prev);
    sb_init(&cur);
    size_t run = 0;
    int have = 0;
    int status = 0;
    for (;;) {
        sb_reset(&cur);
        int rc = uniq_read_record(&r, zero, &cur);
        if (rc < 0) {
            errf("uniq: %s: %s\n", infile, ws_strerror());
            status = 1;
            break;
        }
        if (rc == 0) break;
        const char *line = cur.data ? cur.data : "";
        if (!have) {
            sb_reset(&prev);
            sb_add(&prev, line, cur.len);
            run = 1;
            have = 1;
            continue;
        }
        if (uniq_equal(prev.data ? prev.data : "", line, skip_fields, skip_chars,
                       width, width_set, icase)) {
            run++;
            if (all_dup && !only_uniq) {
                if (run == 2) {
                    if (uniq_emit_line(&sink, prev.data ? prev.data : "", 0, 0, eol) < 0) { status = sink.broken ? 141 : 1; break; }
                }
                if (uniq_emit_line(&sink, line, 0, 0, eol) < 0) { status = sink.broken ? 141 : 1; break; }
            }
        } else {
            if (!all_dup) {
                int show = 1;
                if (only_dup && run < 2) show = 0;
                if (only_uniq && run > 1) show = 0;
                if (show) {
                    if (uniq_emit_line(&sink, prev.data ? prev.data : "", run, count, eol) < 0) {
                        status = sink.broken ? 141 : 1;
                        break;
                    }
                }
            }
            strbuf tmp = prev;
            prev = cur;
            cur = tmp;
            sb_reset(&cur);
            run = 1;
        }
        if (!sink.is_file) io_flush(ws_io);
    }
    if (have && !all_dup && status == 0) {
        int show = 1;
        if (only_dup && run < 2) show = 0;
        if (only_uniq && run > 1) show = 0;
        if (show && uniq_emit_line(&sink, prev.data ? prev.data : "", run, count, eol) < 0)
            status = sink.broken ? 141 : 1;
    }
    if (!sink.is_file) io_flush(ws_io);
    if (sink.is_file) fs_close(sink.file);
    if (h != ws_io->in) fs_close(h);
    sb_free(&prev);
    sb_free(&cur);
    return status;
}
/* ------------------------------------------------------------------- cut */

static int range_contains(const int *lo, const int *hi, int n, int value) {
    for (int i = 0; i < n; i++)
        if (value >= lo[i] && (hi[i] < 0 || value <= hi[i])) return 1;
    return 0;
}

static int parse_ranges(const char *spec, int *lo, int *hi, int max) {
    int n = 0;
    const char *p = spec;
    if (!*p) return -1;
    while (*p) {
        if (n >= max) return -1;
        int a = 0, b = 0;
        int has_lo = 0, has_hi = 0;
        if (isdigit((unsigned char)*p)) {
            char *endp = NULL;
            long v = strtol(p, &endp, 10);
            if (v < 1 || v > 100000000L) return -1;
            a = (int)v;
            p = endp;
            has_lo = 1;
        }
        if (*p == '-') {
            p++;
            if (isdigit((unsigned char)*p)) {
                char *endp = NULL;
                long v = strtol(p, &endp, 10);
                if (v < 1 || v > 100000000L) return -1;
                b = (int)v;
                p = endp;
            } else {
                b = -1; /* N- : open ended */
            }
            has_hi = 1;
        } else {
            if (!has_lo) return -1;
            b = a;
            has_hi = 1;
        }
        if (!has_lo) {
            /* -M is accepted as 1-M; a bare '-' is not a valid list. */
            if (b <= 0) return -1;
            a = 1;
        }
        if (!has_hi || b == 0) return -1;
        if (b != -1 && b < a) return -1;
        lo[n] = a;
        hi[n] = b;
        n++;
        if (*p == ',') {
            p++;
            if (!*p) return -1;
            continue;
        }
        if (*p) return -1;
    }
    return n;
}

static int cut_process_line(strbuf *outb, const char *line, int mode, char delim,
                            int complement, int only_delimited,
                            const int *lo, const int *hi, int n, const char *od) {
    if (mode == 1) {
        if (!delim || !strchr(line, delim)) {
            if (!only_delimited) {
                sb_adds(outb, line);
                sb_addc(outb, '\n');
            }
            return 0;
        }
        strvec fields;
        sv_init(&fields);
        /* split manually: strtok would merge runs of delimiters and lose
           the empty fields that cut has to be able to select */
        const char *fs = line;
        for (;;) {
            const char *fe = strchr(fs, delim);
            if (!fe) {
                sv_push(&fields, fs);
                break;
            }
            char *piece = xstrndup(fs, (size_t)(fe - fs));
            sv_push_own(&fields, piece);
            fs = fe + 1;
        }
        int printed = 0;
        for (size_t f = 0; f < fields.count; f++) {
            int idx = (int)f + 1;
            int take = range_contains(lo, hi, n, idx);
            if (complement) take = !take;
            if (!take) continue;
            if (printed) sb_adds(outb, od);
            sb_adds(outb, fields.items[f]);
            printed = 1;
        }
        sb_addc(outb, '\n');
        sv_free(&fields);
    } else {
        size_t len = strlen(line);
        int printed = 0;
        for (size_t c = 0; c < len; c++) {
            int idx = (int)c + 1;
            int take = range_contains(lo, hi, n, idx);
            if (complement) take = !take;
            if (!take) continue;
            sb_addc(outb, line[c]);
            printed = 1;
        }
        if (printed || !only_delimited) sb_addc(outb, '\n');
    }
    return 0;
}

static int cut_stream(HANDLE h, int mode, char delim, int complement, int only_delimited,
                      const int *lo, const int *hi, int n, const char *od) {
    text_reader r;
    text_reader_init(&r, h);
    strbuf line, outb;
    sb_init(&line);
    sb_init(&outb);
    int status = 0;
    for (;;) {
        int rc = text_reader_line(&r, &line, NULL);
        if (rc < 0) { status = 1; break; }
        if (rc == 0) break;
        cut_process_line(&outb, line.data ? line.data : "", mode, delim, complement,
                         only_delimited, lo, hi, n, od);
        if (outb.len) {
            io_write(ws_io, 0, outb.data, outb.len);
            io_flush(ws_io);
            outb.len = 0;
        }
        if (ws_pipe_broken()) { status = 141; break; }
        if (ws_cancel_requested()) { status = 130; break; }
    }
    sb_free(&outb);
    sb_free(&line);
    return status;
}

int applet_cut(int argc, char **argv) {
    int lo[128], hi[128], n = 0;
    int mode = 0;
    char delim = '\t';
    int complement = 0, only_delimited = 0;
    const char *outdelim = NULL;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) { i++; break; }
        if (strcmp(a, "--complement") == 0) { complement = 1; continue; }
        if (strcmp(a, "--only-delimited") == 0) { only_delimited = 1; continue; }
        if (strcmp(a, "--output-delimiter") == 0 || strcmp(a, "--delimiter") == 0) {
            if (i + 1 >= argc) {
                errf("cut: option '%s' requires an argument\n", a);
                return 1;
            }
            const char *v = argv[++i];
            if (a[2] == 'd') {
                if (strlen(v) != 1) { errf("cut: the delimiter must be a single character\n"); return 1; }
                delim = v[0];
            } else outdelim = v;
            continue;
        }
        if (strncmp(a, "--output-delimiter=", 19) == 0) { outdelim = a + 19; continue; }
        if (strncmp(a, "--delimiter=", 12) == 0) {
            const char *v = a + 12;
            if (strlen(v) != 1) { errf("cut: the delimiter must be a single character\n"); return 1; }
            delim = v[0];
            continue;
        }
        if (strcmp(a, "--fields") == 0 || strcmp(a, "--characters") == 0 || strcmp(a, "--bytes") == 0) {
            if (i + 1 >= argc) { errf("cut: option '%s' requires an argument\n", a); return 1; }
            mode = a[2] == 'f' ? 1 : a[2] == 'c' ? 2 : 3;
            const char *v = argv[++i];
            n = parse_ranges(v, lo, hi, 128);
            if (n < 0) { errf("cut: invalid range: '%s'\n", v); return 1; }
            continue;
        }
        if (strncmp(a, "--fields=", 9) == 0 || strncmp(a, "--characters=", 13) == 0 ||
            strncmp(a, "--bytes=", 8) == 0) {
            const char *v = a[2] == 'f' ? a + 9 : a[2] == 'c' ? a + 13 : a + 8;
            mode = a[2] == 'f' ? 1 : a[2] == 'c' ? 2 : 3;
            n = parse_ranges(v, lo, hi, 128);
            if (n < 0) { errf("cut: invalid range: '%s'\n", v); return 1; }
            continue;
        }
        if (strcmp(a, "-s") == 0) { only_delimited = 1; continue; }
        if (strcmp(a, "-n") == 0) continue; /* -n is accepted for POSIX compatibility */
        if (a[0] != '-' || !a[1]) break;
        if (a[1] == 'd') {
            const char *v = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) { errf("cut: option requires an argument -- 'd'\n"); return 1; }
            if (strlen(v) != 1) { errf("cut: the delimiter must be a single character\n"); return 1; }
            delim = v[0];
            continue;
        }
        if (a[1] == 'f' || a[1] == 'c' || a[1] == 'b') {
            const char *v = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) { errf("cut: option requires an argument -- '%c'\n", a[1]); return 1; }
            mode = a[1] == 'f' ? 1 : a[1] == 'c' ? 2 : 3;
            n = parse_ranges(v, lo, hi, 128);
            if (n < 0) { errf("cut: invalid range: '%s'\n", v); return 1; }
            continue;
        }
        if (a[1] == 's' && !a[2]) { only_delimited = 1; continue; }
        errf("cut: invalid option -- '%s'\n", a);
        return 1;
    }
    if (!mode) {
        errf("cut: you must specify a list of bytes, characters, or fields\n");
        return 1;
    }
    char odelim[2] = {delim, 0};
    const char *od = outdelim ? outdelim : odelim;
    int status = 0;
    int nfiles = argc - i;
    if (nfiles == 0) {
        status = cut_stream(ws_io->in, mode, delim, complement, only_delimited, lo, hi, n, od);
        if (ws_pipe_broken()) status = 141;
        return status;
    }
    for (; i < argc; i++) {
        HANDLE h;
        if (fs_open_read(argv[i], &h) < 0) {
            errf("cut: %s: %s\n", argv[i], ws_strerror());
            status = 1;
            continue;
        }
        int st = cut_stream(h, mode, delim, complement, only_delimited, lo, hi, n, od);
        if (h != ws_io->in) fs_close(h);
        if (st == 1) {
            errf("cut: %s: %s\n", argv[i], ws_strerror());
            status = 1;
        } else if (st != 0) {
            return st;
        }
    }
    return status;
}
/* -------------------------------------------------------------------- tr */

static int tr_expand(const char *s, int *out, int *n, int max) {
    while (*s && *n < max) {
        int c;
        if (*s == '\\' && s[1]) {
            s++;
            switch (*s) {
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            case 'a': c = '\a'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'v': c = '\v'; break;
            case '\\': c = '\\'; break;
            default:
                if (*s >= '0' && *s <= '7') {
                    /* \0 是 NUL，\ooo 最多三位八进制（GNU tr 的写法） */
                    int v = 0, d = 0;
                    while (d < 3 && *s >= '0' && *s <= '7') {
                        v = v * 8 + (*s - '0');
                        s++;
                        d++;
                    }
                    c = v & 0xFF;
                    out[(*n)++] = c;
                    continue;
                }
                c = (unsigned char)*s;
                break;
            }
            s++;
            out[(*n)++] = c;
            continue;
        }
        /* [:alpha:] and friends: C locale, emitted in ascending byte order
           (the order GNU tr uses when mapping a class to a shorter SET2). */
        if (*s == '[' && s[1] == ':') {
            const char *close = strstr(s, ":]");
            if (close) {
                size_t len = (size_t)(close - (s + 2));
                const char *name = s + 2;
                if (len == 5 && !strncmp(name, "alpha", 5)) {
                    for (int k = 'A'; k <= 'Z' && *n < max; k++) out[(*n)++] = k;
                    for (int k = 'a'; k <= 'z' && *n < max; k++) out[(*n)++] = k;
                } else if (len == 5 && !strncmp(name, "alnum", 5)) {
                    for (int k = '0'; k <= '9' && *n < max; k++) out[(*n)++] = k;
                    for (int k = 'A'; k <= 'Z' && *n < max; k++) out[(*n)++] = k;
                    for (int k = 'a'; k <= 'z' && *n < max; k++) out[(*n)++] = k;
                } else if (len == 6 && !strncmp(name, "xdigit", 6)) {
                    for (int k = '0'; k <= '9' && *n < max; k++) out[(*n)++] = k;
                    for (int k = 'A'; k <= 'F' && *n < max; k++) out[(*n)++] = k;
                    for (int k = 'a'; k <= 'f' && *n < max; k++) out[(*n)++] = k;
                } else if (len == 5 && !strncmp(name, "digit", 5)) {
                    for (int k = '0'; k <= '9' && *n < max; k++) out[(*n)++] = k;
                } else if (len == 5 && !strncmp(name, "upper", 5)) {
                    for (int k = 'A'; k <= 'Z' && *n < max; k++) out[(*n)++] = k;
                } else if (len == 5 && !strncmp(name, "lower", 5)) {
                    for (int k = 'a'; k <= 'z' && *n < max; k++) out[(*n)++] = k;
                } else if (len == 5 && !strncmp(name, "space", 5)) {
                    static const char ws[] = "\t\n\v\f\r ";
                    for (const char *q = ws; *q && *n < max; q++) out[(*n)++] = (unsigned char)*q;
                } else if (len == 5 && !strncmp(name, "blank", 5)) {
                    out[(*n)++] = '\t';
                    if (*n < max) out[(*n)++] = ' ';
                } else if (len == 5 && !strncmp(name, "punct", 5)) {
                    static const int ranges[][2] = {{'!', '/'}, {':', '@'}, {'[', '`'}, {'{', '~'}};
                    for (size_t ri = 0; ri < sizeof ranges / sizeof ranges[0]; ri++)
                        for (int k = ranges[ri][0]; k <= ranges[ri][1] && *n < max; k++)
                            out[(*n)++] = k;
                } else if (len == 5 && !strncmp(name, "cntrl", 5)) {
                    for (int k = 0; k < 32 && *n < max; k++) out[(*n)++] = k;
                    if (*n < max) out[(*n)++] = 127;
                } else if (len == 5 && !strncmp(name, "print", 5)) {
                    for (int k = ' '; k <= '~' && *n < max; k++) out[(*n)++] = k;
                } else if (len == 5 && !strncmp(name, "graph", 5)) {
                    for (int k = '!'; k <= '~' && *n < max; k++) out[(*n)++] = k;
                } else {
                    errf("tr: invalid character class '%.*s'\n", (int)len, name);
                    return -1;
                }
                s = close + 2;
                continue;
            }
        }
        c = (unsigned char)*s++;
        if (*s == '-' && s[1]) {
            s++;
            int hi = (unsigned char)*s++;
            if (hi < c) {
                errf("tr: range-endpoints of '%c-%c' are in reverse collating sequence order\n",
                     c, hi);
                return -1;
            }
            for (int k = c; k <= hi && *n < max; k++) out[(*n)++] = k;
        } else {
            out[(*n)++] = c;
        }
    }
    return 0;
}

/* tr — 字符转换或删除。
 * 用法：tr [-d] [-s] 集合1 [集合2]
 * 要点：按字节处理，支持区间与字符类。
 */
int applet_tr(int argc, char **argv) {
    int del = 0, squeeze = 0, complement = 0, truncate_set = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) { i++; break; }
        if (strcmp(argv[i], "--delete") == 0) { del = 1; continue; }
        if (strcmp(argv[i], "--squeeze-repeats") == 0) { squeeze = 1; continue; }
        if (strcmp(argv[i], "--complement") == 0) { complement = 1; continue; }
        if (strcmp(argv[i], "--truncate-set1") == 0) { truncate_set = 1; continue; }
        if (strncmp(argv[i], "--", 2) == 0 && argv[i][2]) {
            errf("tr: unrecognized option '%s'\n", argv[i]);
            errf("Try 'tr --help' for more information.\n");
            return 1;
        }
        if (argv[i][0] != '-' || !argv[i][1]) break;
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 'd': del = 1; break;
            case 's': squeeze = 1; break;
            case 't': truncate_set = 1; break;
            case 'c':
            case 'C': complement = 1; break;
            default:
                errf("tr: invalid option -- '%c'\n", *p);
                errf("Try 'tr --help' for more information.\n");
                return 1;
            }
        }
    }
    if (i >= argc) {
        errf("tr: missing operand\n");
        errf("Try 'tr --help' for more information.\n");
        return 1;
    }
    /* GNU tr 从不读文件参数：多余的参数一律报错。删+压时允许第二个空集合。 */
    int nops = argc - i;
    if (del && !squeeze) {
        if (nops > 1) {
            errf("tr: extra operand '%s'\n", argv[i + 1]);
            errf("Only one string may be given when deleting without squeezing repeats.\n");
            errf("Try 'tr --help' for more information.\n");
            return 1;
        }
    } else if (del && squeeze) {
        if (nops > 2) {
            errf("tr: extra operand '%s'\n", argv[i + 2]);
            errf("Try 'tr --help' for more information.\n");
            return 1;
        }
    } else if (nops == 1) {
        if (!squeeze) { /* tr -s SET 只需要一个集合 */
            errf("tr: missing operand after '%s'\n", argv[i]);
            errf("Two strings must be given when translating.\n");
            errf("Try 'tr --help' for more information.\n");
            return 1;
        }
    } else if (nops > 2) {
        errf("tr: extra operand '%s'\n", argv[i + 2]);
        errf("Try 'tr --help' for more information.\n");
        return 1;
    }
    int set1[512], set2[512];
    int n1 = 0, n2 = 0;
    if (tr_expand(argv[i], set1, &n1, 512) < 0) return 1;
    if (i + 1 < argc && tr_expand(argv[i + 1], set2, &n2, 512) < 0) return 1;
    /* -t：把 SET1 截断到与 SET2 等长，后面的字符不参与映射 */
    if (truncate_set && !del && n2 > 0 && n1 > n2) n1 = n2;
    int map[256];
    unsigned char in1[256];
    for (int k = 0; k < 256; k++) map[k] = k;
    memset(in1, 0, sizeof(in1));
    for (int k = 0; k < n1; k++) in1[set1[k] & 0xFF] = 1;
    if (complement)
        for (int k = 0; k < 256; k++) in1[k] = (unsigned char)!in1[k];
    if (!del && n2 > 0) {
        /* GNU maps SET1 characters in the order they were specified, not in
           ascending byte order; `tr cba 123` must turn c->1, b->2, a->3.
           For -c the complement itself is enumerated in byte order. */
        int idx = 0;
        if (complement) {
            for (int k = 0; k < 256; k++) {
                if (!in1[k]) continue;
                map[k] = set2[idx < n2 ? idx : n2 - 1] & 0xFF;
                idx++;
            }
        } else {
            for (int k = 0; k < n1; k++) {
                int ch = set1[k] & 0xFF;
                map[ch] = set2[idx < n2 ? idx : n2 - 1] & 0xFF;
                idx++;
            }
        }
    }
    /* GNU squeezes repeats of the last SET given: SET2 when present, else
       SET1 (or its complement with -c). This also applies with -d. */
    int sq[256];
    memset(sq, 0, sizeof(sq));
    if (squeeze) {
        if (n2 > 0) {
            for (int k = 0; k < n2; k++) sq[set2[k] & 0xFF] = 1;
        } else {
            for (int k = 0; k < 256; k++) sq[k] = in1[k];
        }
    }
    /* Stream in 64 KiB chunks and flush each converted chunk so `tr` behaves
       as a live filter in pipelines and coprocesses instead of waiting for
       EOF before emitting anything. Squeeze state (`prev`) survives chunks. */
    strbuf outb;
    sb_init(&outb);
    char buf[65536];
    int prev = -1;
    int status = 0;
    for (;;) {
        size_t got = 0;
        int rc = fs_read_chunk(ws_io->in, buf, sizeof buf, &got);
        if (rc < 0) {
            errf("tr: %s\n", ws_strerror());
            status = 1;
            break;
        }
        if (rc == 0) break;
        for (size_t k = 0; k < got; k++) {
            int c = (unsigned char)buf[k];
            if (del && in1[c]) continue;
            if (!del) c = map[c];
            if (squeeze && c == prev && sq[c]) continue;
            sb_addc(&outb, (char)c);
            prev = c;
        }
        if (outb.len) {
            io_write(ws_io, 0, outb.data, outb.len);
            io_flush(ws_io);
            outb.len = 0;
        }
        if (ws_pipe_broken()) { status = 141; break; }
        if (ws_cancel_requested()) { status = 130; break; }
    }
    sb_free(&outb);
    return status;
}

/* ---------------------------------------------------------- tac / rev / nl */

/* GNU tac: 记录之间的分隔符默认归前一条记录所有，-b 时归后一条 */
/* tac — 逆序输出行。
 * 用法：tac [文件...]
 * 要点：按行逆序，不反转行内字符。
 */
int applet_tac(int argc, char **argv) {
    const char *sep = "\n";
    int before = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        if (argv[i][0] != '-' || !argv[i][1]) break;
        const char *p = argv[i] + 1;
        while (*p) {
            if (*p == 'b') {
                before = 1;
                p++;
            } else if (*p == 'r') {
                p++; /* 正则分隔符按字面处理 */
            } else if (*p == 's') {
                if (p[1]) {
                    sep = p + 1;
                    p = "";
                } else if (i + 1 < argc) {
                    sep = argv[++i];
                    p = "";
                } else {
                    errf("tac: option requires an argument -- 's'\n");
                    return 1;
                }
            } else {
                errf("tac: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    int status = 0;
    do {
        const char *path = (i < argc) ? argv[i] : "-";
        HANDLE h;
        if (fs_open_read(path, &h) < 0) {
            errf("tac: %s: %s\n", path, ws_strerror());
            status = 1;
            i++;
            continue;
        }
        strbuf sb;
        sb_init(&sb);
        fs_read_all(h, &sb);
        if (h != ws_io->in) fs_close(h);
        const char *data = sb.data ? sb.data : "";
        size_t len = sb.len, sl = strlen(sep);
        if (!sl) { /* 空分隔符等于不分隔 */
            io_write(ws_io, 0, data, len);
            sb_free(&sb);
            i++;
            continue;
        }
        size_t *offs = (size_t *)xmalloc(sizeof(size_t) * (len / sl + 1));
        size_t noff = 0;
        for (size_t k = 0; k + sl <= len;) {
            if (memcmp(data + k, sep, sl) == 0) {
                offs[noff++] = k;
                k += sl;
            } else {
                k++;
            }
        }
        size_t nrec = noff + 1;
        for (size_t r = nrec; r > 0; r--) {
            size_t k = r - 1;
            size_t start, end;
            if (before) {
                start = k ? offs[k - 1] : 0;
                end = (k < noff) ? offs[k] : len;
            } else {
                start = k ? offs[k - 1] + sl : 0;
                end = (k < noff) ? offs[k] + sl : len;
            }
            if (end < start) end = start;
            io_write(ws_io, 0, data + start, end - start);
        }
        xfree(offs);
        sb_free(&sb);
        i++;
    } while (i < argc);
    return status;
}

/* rev — 反转每行字符。
 * 用法：rev [文件...]
 * 要点：按 UTF-8 码点反转，不拆坏多字节字符。
 */
static int rev_stream(HANDLE h) {
    text_reader r;
    text_reader_init(&r, h);
    strbuf line, outb;
    sb_init(&line);
    sb_init(&outb);
    int status = 0;
    for (;;) {
        int rc = text_reader_line(&r, &line, NULL);
        if (rc < 0) { status = 1; break; }
        if (rc == 0) break;
        sb_reset(&outb);
        for (size_t j = line.len; j > 0; j--) sb_addc(&outb, line.data[j - 1]);
        sb_addc(&outb, '\n');
        io_write(ws_io, 0, outb.data ? outb.data : "", outb.len);
        io_flush(ws_io);
        if (ws_pipe_broken()) { status = 141; break; }
        if (ws_cancel_requested()) { status = 130; break; }
    }
    sb_free(&outb);
    sb_free(&line);
    return status;
}

int applet_rev(int argc, char **argv) {
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) { i++; break; }
        if (argv[i][0] == '-' && argv[i][1]) {
            if (argv[i][1] == '-') errf("rev: unrecognized option '%s'\n", argv[i]);
            else errf("rev: invalid option -- '%c'\n", argv[i][1]);
            return 1;
        }
        break;
    }
    int status = 0;
    if (i >= argc) {
        status = rev_stream(ws_io->in);
        return status;
    }
    for (; i < argc; i++) {
        HANDLE h;
        if (fs_open_read(argv[i], &h) < 0) {
            errf("rev: %s: %s\n", argv[i], ws_strerror());
            status = 1;
            continue;
        }
        int st = rev_stream(h);
        if (h != ws_io->in) fs_close(h);
        if (st == 1) {
            errf("rev: %s: %s\n", argv[i], ws_strerror());
            status = 1;
        } else if (st != 0) {
            return st;
        }
    }
    return status;
}
/* nl 的选项值可以贴着写（-w2、-ba）也可以分开写（-w 2、-b a） */
static const char *nl_value(int argc, char **argv, int *i, const char *a) {
    if (a[2]) return a + 2;
    if (*i + 1 < argc) return argv[++(*i)];
    return NULL;
}

static int nl_parse_int(const char *v, int *out) {
    if (!v || !*v) return -1;
    char *end = NULL;
    long x = strtol(v, &end, 10);
    if (!end || end == v || *end || x < -2147483647L || x > 2147483647L) return -1;
    *out = (int)x;
    return 0;
}

/* nl — 给行编号。逐行流式处理；多个文件共享同一编号序列。 */
int applet_nl(int argc, char **argv) {
    int number_style = 't'; /* -b a 全部行；t 只非空行；n 不编号 */
    int start = 1, increment = 1, width = 6;
    char numfmt = 'r';
    const char *sep = "\t";
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) break;
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (a[1] == '-') {
            errf("nl: unrecognized option '%s'\n", a);
            return 1;
        }
        const char *v = NULL;
        switch (a[1]) {
        case 'b':
            v = nl_value(argc, argv, &i, a);
            if (!v) { errf("nl: option requires an argument -- 'b'\n"); return 1; }
            if (strlen(v) != 1 || (v[0] != 'a' && v[0] != 't' && v[0] != 'n')) {
                errf("nl: invalid body numbering style: '%s'\n", v);
                return 1;
            }
            number_style = v[0];
            break;
        case 'v':
            v = nl_value(argc, argv, &i, a);
            if (!v) { errf("nl: option requires an argument -- 'v'\n"); return 1; }
            if (nl_parse_int(v, &start) < 0) {
                errf("nl: invalid starting line number: '%s'\n", v);
                return 1;
            }
            break;
        case 'i':
            v = nl_value(argc, argv, &i, a);
            if (!v) { errf("nl: option requires an argument -- 'i'\n"); return 1; }
            if (nl_parse_int(v, &increment) < 0) {
                errf("nl: invalid line number increment: '%s'\n", v);
                return 1;
            }
            break;
        case 'w':
            v = nl_value(argc, argv, &i, a);
            if (!v) { errf("nl: option requires an argument -- 'w'\n"); return 1; }
            if (nl_parse_int(v, &width) < 0 || width <= 0 || width > 1000000) {
                errf("nl: invalid line number field width: '%s'\n", v);
                return 1;
            }
            break;
        case 's':
            v = nl_value(argc, argv, &i, a);
            if (!v) { errf("nl: option requires an argument -- 's'\n"); return 1; }
            sep = v;
            break;
        case 'n':
            v = nl_value(argc, argv, &i, a);
            if (!v) { errf("nl: option requires an argument -- 'n'\n"); return 1; }
            if (strcmp(v, "ln") == 0) numfmt = 'l';
            else if (strcmp(v, "rz") == 0) numfmt = 'z';
            else if (strcmp(v, "rn") == 0) numfmt = 'r';
            else {
                errf("nl: invalid line numbering format: '%s'\n", v);
                return 1;
            }
            break;
        default:
            errf("nl: invalid option -- '%c'\n", a[1]);
            return 1;
        }
    }
    int status = 0;
    int num = start;
    int nfiles = argc - i;
    int first = nfiles ? i : 0;
    int last = nfiles ? argc : 1;
    for (int fi = first; fi < last; fi++) {
        const char *path = nfiles ? argv[fi] : "-";
        HANDLE h;
        if (fs_open_read(path, &h) < 0) {
            errf("nl: %s: %s\n", path, ws_strerror());
            status = 1;
            continue;
        }
        text_reader r;
        text_reader_init(&r, h);
        strbuf line;
        sb_init(&line);
        for (;;) {
            int rc = text_reader_line(&r, &line, NULL);
            if (rc < 0) {
                errf("nl: %s: %s\n", path, ws_strerror());
                status = 1;
                break;
            }
            if (rc == 0) break;
            const char *text = line.data ? line.data : "";
            int blank = text[0] == 0;
            if (number_style == 'a' || (number_style == 't' && !blank)) {
                if (numfmt == 'l') outf("%-*d%s%s\n", width, num, sep, text);
                else if (numfmt == 'z') outf("%0*d%s%s\n", width, num, sep, text);
                else outf("%*d%s%s\n", width, num, sep, text);
                num += increment;
            } else {
                /* GNU 不给空行编号时也不打分隔符：宽度个空格再多一个空格，再输出原文 */
                outf("%*s %s\n", width, "", text);
            }
            io_flush(ws_io);
            if (ws_pipe_broken()) { status = 141; break; }
            if (ws_cancel_requested()) { status = 130; break; }
        }
        sb_free(&line);
        if (h != ws_io->in) fs_close(h);
        if (status == 141 || status == 130) break;
    }
    return status;
}
/* fold — 强制折行。
 * 用法：fold [-w 宽度] [文件...]
 * 要点：按宽度折行且不拆开 UTF-8 码点。
 */

static int fold_cols(const char *s, size_t n, int bytes_mode) {
    int col = 0;
    for (size_t k = 0; k < n; k++) {
        unsigned char c = (unsigned char)s[k];
        if (bytes_mode || (c != '\t' && c != '\b' && c != '\r')) col++;
        else if (c == '\t') col += 8 - (col % 8);
        else if (c == '\b') { if (col > 0) col--; }
        else col = 0;
    }
    return col;
}

static int fold_stream(HANDLE h, int width, int break_spaces, int bytes_mode) {
    text_reader r;
    text_reader_init(&r, h);
    strbuf src, line;
    sb_init(&src);
    sb_init(&line);
    int status = 0;
    for (;;) {
        int had_nl = 0;
        int rc = text_reader_line(&r, &src, &had_nl);
        if (rc < 0) { status = 1; break; }
        if (rc == 0) break;
        int col = 0, last_space = -1;
        sb_reset(&line);
        const char *data = src.data ? src.data : "";
        for (size_t k = 0; k < src.len; k++) {
            char c = data[k];
            int add;
            if (bytes_mode || (c != '\t' && c != '\b' && c != '\r')) add = 1;
            else if (c == '\t') add = 8 - (col % 8);
            else if (c == '\b') add = col > 0 ? -1 : 0;
            else add = -col;
            /* A character that would push the line past `width` starts a new one. */
            if (width > 0 && line.len > 0 && col + add > width) {
                if (break_spaces && last_space > 0) {
                    io_write(ws_io, 0, line.data, (size_t)last_space);
                    out("\n");
                    size_t rest = line.len - (size_t)last_space;
                    memmove(line.data, line.data + last_space, rest);
                    line.len = rest;
                    line.data[rest] = 0;
                    col = fold_cols(line.data, rest, bytes_mode);
                    last_space = -1;
                    for (size_t t = 0; t < rest; t++)
                        if (line.data[t] == ' ' || line.data[t] == '\t') last_space = (int)t + 1;
                } else {
                    io_write(ws_io, 0, line.data, line.len);
                    out("\n");
                    sb_reset(&line);
                    col = 0;
                    last_space = -1;
                }
                io_flush(ws_io);
                if (bytes_mode || (c != '\t' && c != '\b' && c != '\r')) add = 1;
                else if (c == '\t') add = 8;
                else if (c == '\b') add = 0;
                else add = 0;
            }
            sb_addc(&line, c);
            col += add;
            if (col < 0) col = 0;
            if (c == ' ' || c == '\t') last_space = (int)line.len;
        }
        io_write(ws_io, 0, line.data ? line.data : "", line.len);
        if (had_nl) out("\n");
        io_flush(ws_io);
        if (ws_pipe_broken()) { status = 141; break; }
        if (ws_cancel_requested()) { status = 130; break; }
    }
    sb_free(&line);
    sb_free(&src);
    return status;
}

static int fold_set_width(const char *v, int *width) {
    if (!v) {
        errf("fold: option requires an argument -- 'w'\n");
        return -1;
    }
    char *end = NULL;
    long w = strtol(v, &end, 10);
    if (!end || end == v || *end || w <= 0 || w > 1000000L) {
        errf("fold: invalid number of columns: '%s'\n", v);
        return -1;
    }
    *width = (int)w;
    return 0;
}

int applet_fold(int argc, char **argv) {
    int width = 80, break_spaces = 0, bytes_mode = 0;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (strcmp(a, "--spaces") == 0) { break_spaces = 1; continue; }
        if (strcmp(a, "--bytes") == 0) { bytes_mode = 1; continue; }
        if (strcmp(a, "--width") == 0) {
            if (i + 1 >= argc) {
                errf("fold: option '--width' requires an argument\n");
                return 1;
            }
            if (fold_set_width(argv[++i], &width) < 0) return 1;
            continue;
        }
        if (strncmp(a, "--width=", 8) == 0) {
            if (fold_set_width(a + 8, &width) < 0) return 1;
            continue;
        }
        if (a[0] == '-' && a[1] == '-') {
            errf("fold: unrecognized option '%s'\n", a);
            return 1;
        }
        if (a[0] != '-' || !a[1]) break;
        for (const char *p = a + 1; *p; p++) {
            if (*p == 's') break_spaces = 1;
            else if (*p == 'b') bytes_mode = 1;
            else if (*p == 'w') {
                const char *v = p[1] ? p + 1 : (i + 1 < argc ? argv[++i] : NULL);
                if (fold_set_width(v, &width) < 0) return 1;
                break;
            } else {
                errf("fold: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    int status = 0;
    if (i >= argc) return fold_stream(ws_io->in, width, break_spaces, bytes_mode);
    for (; i < argc; i++) {
        HANDLE h;
        if (fs_open_read(argv[i], &h) < 0) {
            errf("fold: %s: %s\n", argv[i], ws_strerror());
            status = 1;
            continue;
        }
        int st = fold_stream(h, width, break_spaces, bytes_mode);
        if (h != ws_io->in) fs_close(h);
        if (st == 1) {
            errf("fold: %s: %s\n", argv[i], ws_strerror());
            status = 1;
        } else if (st != 0) {
            return st;
        }
    }
    return status;
}
/* split 的后缀：-d 用十进制、-a 定宽，否则按 a..z 的 26 进制字母 */
static void split_name(char *buf, size_t cap, const char *prefix, long part, int alen, int numeric) {
    char tail[64];
    if (numeric) {
        snprintf(tail, sizeof tail, "%0*ld", alen, part);
    } else {
        for (int k = alen - 1; k >= 0; k--) {
            tail[k] = (char)('a' + (part % 26));
            part /= 26;
        }
        tail[alen] = 0;
    }
    snprintf(buf, cap, "%s%s", prefix, tail);
}

/* split — 切分文件。
 * 用法：split [-b 字节] [-l 行数] [文件] [前缀]
 * 要点：后缀长度按 GNU 规则由数量推导。
 */
int applet_split(int argc, char **argv) {
    long lines_per = 1000, bytes_per = -1;
    int alen = 2, numeric = 0;
    const char *prefix = "x";
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) break;
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (strcmp(a, "-d") == 0) {
            numeric = 1;
            continue;
        }
        if (a[1] == 'l' || a[1] == 'b' || a[1] == 'a' || a[1] == 'n') {
            char opt = a[1];
            const char *v = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("split: option requires an argument -- '%c'\n", opt);
                return 1;
            }
            if (opt == 'l') lines_per = atol(v);
            else if (opt == 'b') bytes_per = atol(v);
            else if (opt == 'a') alen = atoi(v);
            else {
                errf("split: -n is not supported\n");
                return 1;
            }
            if (alen < 1 || alen > 32) {
                errf("split: invalid suffix length\n");
                return 1;
            }
            continue;
        }
        errf("split: invalid option -- '%s'\n", a + 1);
        return 1;
    }
    /* usage: split [OPTION]... [FILE [PREFIX]] */
    const char *path = "-";
    if (i < argc) path = argv[i++];
    if (i < argc) prefix = argv[i++];
    HANDLE h;
    if (fs_open_read(path, &h) < 0) {
        errf("split: %s: %s\n", path, ws_strerror());
        return 1;
    }
    strbuf sb;
    sb_init(&sb);
    fs_read_all(h, &sb);
    if (h != ws_io->in) fs_close(h);
    int part = 0;
    char name[600];
    if (bytes_per > 0) {
        size_t off = 0;
        while (off < sb.len) {
            size_t n = (size_t)bytes_per;
            if (off + n > sb.len) n = sb.len - off;
            split_name(name, sizeof(name), prefix, part, alen, numeric);
            if (xwrite_str(name, sb.data + off, n, 0) < 0) {
                errf("split: cannot write %s: %s\n", name, ws_strerror());
                sb_free(&sb);
                return 1;
            }
            off += n;
            part++;
        }
    } else {
        size_t start = 0;
        long count = 0;
        for (size_t k = 0; k <= sb.len; k++) {
            if (k == sb.len || sb.data[k] == '\n') {
                if (k < sb.len) count++;
                if (count >= lines_per || k == sb.len) {
                    if (k > start || count > 0) {
                        split_name(name, sizeof(name), prefix, part, alen, numeric);
                        size_t n = (k < sb.len ? k + 1 : k) - start;
                        if (n > 0 && xwrite_str(name, sb.data + start, n, 0) < 0) {
                            errf("split: cannot write %s\n", name);
                            sb_free(&sb);
                            return 1;
                        }
                        part++;
                        start = k + 1;
                        count = 0;
                    }
                }
            }
        }
    }
    sb_free(&sb);
    return 0;
}

/* strings — 提取可打印字符串。
 * 用法：strings [-n 长度] [文件...]
 * 要点：默认最少 4 个字符。
 */

int applet_strings(int argc, char **argv) {
    int minlen = 4;
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) { i++; break; }
        if (strcmp(argv[i], "-n") == 0) {
            if (i + 1 >= argc) {
                errf("strings: option requires an argument -- 'n'\n");
                return 1;
            }
            minlen = atoi(argv[++i]);
            continue;
        }
        if (strncmp(argv[i], "-n", 2) == 0 && argv[i][2]) {
            minlen = atoi(argv[i] + 2);
            continue;
        }
        if (strcmp(argv[i], "-a") == 0 || strcmp(argv[i], "--all") == 0) continue;
        if (argv[i][0] == '-' && argv[i][1]) {
            if (argv[i][1] == '-') errf("strings: unrecognized option '%s'\n", argv[i]);
            else errf("strings: invalid option -- '%c'\n", argv[i][1]);
            return 1;
        }
        break;
    }
    if (minlen < 1) minlen = 1;
    const char *path = (i < argc) ? argv[i] : "-";
    HANDLE h;
    if (fs_open_read(path, &h) < 0) {
        errf("strings: %s: %s\n", path, ws_strerror());
        return 1;
    }
    strbuf sb;
    sb_init(&sb);
    fs_read_all(h, &sb);
    if (h != ws_io->in) fs_close(h);
    strbuf cur;
    sb_init(&cur);
    for (size_t k = 0; k <= sb.len; k++) {
        int printable = k < sb.len && (sb.data[k] >= 32 && sb.data[k] < 127);
        if (printable) {
            sb_addc(&cur, sb.data[k]);
        } else {
            if (cur.len >= (size_t)minlen) {
                io_write(ws_io, 0, cur.data, cur.len);
                out("\n");
            }
            sb_reset(&cur);
        }
    }
    sb_free(&cur);
    sb_free(&sb);
    return 0;
}

/* ------------------------------------------------------ tab stop helpers */

/* GNU expand/unexpand 的 -t 既接受单个周期（-t 4 每 4 列停一次），也接受
   逗号分隔的显式制表位列表（-t 4,8）；列表按严格递增校验，超过最后一个
   显式制表位后不再有制表位（expand 退化为补一个空格，unexpand 只补空格）。 */
typedef struct {
    int *stops;
    int n;
    int single; /* 单个周期值；列表模式为 0 */
} tabstops;

static int tabstops_parse(const char *spec, tabstops *ts) {
    ts->stops = NULL;
    ts->n = 0;
    ts->single = 0;
    if (!spec || !*spec) return -1;
    const char *p = spec;
    int cap = 0;
    while (*p) {
        char *end = NULL;
        errno = 0;
        long v = strtol(p, &end, 10);
        if (end == p || errno == ERANGE || v <= 0 || v > 1000000) goto bad;
        if (ts->n > 0 && v <= ts->stops[ts->n - 1]) goto bad;
        if (ts->n == cap) {
            cap = cap ? cap * 2 : 4;
            ts->stops = (int *)xrealloc(ts->stops, (size_t)cap * sizeof(int));
        }
        ts->stops[ts->n++] = (int)v;
        p = end;
        if (*p == ',') {
            p++;
            if (!*p) goto bad;
            continue;
        }
        if (*p) goto bad;
    }
    if (ts->n == 1) {
        ts->single = ts->stops[0];
        xfree(ts->stops);
        ts->stops = NULL;
        ts->n = 0;
    }
    return 0;
bad:
    if (ts->stops) xfree(ts->stops);
    ts->stops = NULL;
    ts->n = 0;
    ts->single = 0;
    return -1;
}

static void tabstops_free(tabstops *ts) {
    if (ts->stops) xfree(ts->stops);
    ts->stops = NULL;
    ts->n = 0;
    ts->single = 0;
}

/* col 之后的下一个制表位列；没有（超过显式列表末尾）返回 -1 */
static int tabstops_next(const tabstops *ts, int col) {
    if (ts->single > 0) return (col / ts->single + 1) * ts->single;
    for (int i = 0; i < ts->n; i++)
        if (ts->stops[i] > col) return ts->stops[i];
    return -1;
}

/* 把 [start,end) 区间的空白规范编码为制表符 + 空格 */
static void tabstops_emit_run(strbuf *outb, const tabstops *ts, int start, int end) {
    int col = start;
    while (col < end) {
        int nxt = tabstops_next(ts, col);
        if (nxt > col && nxt <= end) {
            sb_addc(outb, '\t');
            col = nxt;
        } else {
            break;
        }
    }
    while (col < end) {
        sb_addc(outb, ' ');
        col++;
    }
}

/* expand — 制表符转空格。
 * 用法：expand [-i] [-t 制表位列表] [文件...]
 * 要点：默认每 8 列一个制表位；支持逗号分隔的显式制表位。
 */
int applet_expand(int argc, char **argv) {
    tabstops ts = {NULL, 0, 8};
    int initial = 0;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) break;
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (strcmp(a, "--tabs") == 0 || strncmp(a, "--tabs=", 7) == 0) {
            const char *v = a[6] == '=' ? a + 7 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("expand: option '--tabs' requires an argument\n");
                tabstops_free(&ts);
                return 1;
            }
            if (tabstops_parse(v, &ts) != 0) {
                errf("expand: invalid tab size: '%s'\n", v);
                return 1;
            }
            continue;
        }
        if (a[0] == '-' && a[1] == '-') {
            errf("expand: unrecognized option '%s'\n", a);
            tabstops_free(&ts);
            return 1;
        }
        for (const char *p = a + 1; *p; p++) {
            if (*p == 'i') {
                initial = 1;
                continue;
            }
            if (*p == 't') {
                const char *v = p[1] ? p + 1 : (i + 1 < argc ? argv[++i] : NULL);
                if (!v) {
                    errf("expand: option requires an argument -- 't'\n");
                    tabstops_free(&ts);
                    return 1;
                }
                if (tabstops_parse(v, &ts) != 0) {
                    errf("expand: invalid tab size: '%s'\n", v);
                    return 1;
                }
                break;
            }
            errf("expand: invalid option -- '%c'\n", *p);
            tabstops_free(&ts);
            return 1;
        }
    }
    int status = 0;
    int col = 0;
    int lead = 1; /* 本行到此为止只有空白：-i 只展开这一段里的制表符 */
    strbuf outb;
    sb_init(&outb);
    char buf[65536];
    int nfiles = argc - i;
    int first = nfiles ? i : 0;
    int last = nfiles ? argc : 1;
    for (int fi = first; fi < last; fi++) {
        const char *path = nfiles ? argv[fi] : "-";
        HANDLE h;
        if (fs_open_read(path, &h) < 0) {
            errf("expand: %s: %s\n", path, ws_strerror());
            status = 1;
            continue;
        }
        for (;;) {
            size_t got = 0;
            int rc = fs_read_chunk(h, buf, sizeof buf, &got);
            if (rc < 0) {
                errf("expand: %s: %s\n", path, ws_strerror());
                status = 1;
                break;
            }
            if (rc == 0) break;
            for (size_t k = 0; k < got; k++) {
                char c = buf[k];
                if (c == '\t' && (!initial || lead)) {
                    int nxt = tabstops_next(&ts, col);
                    int spaces = (nxt > col) ? (nxt - col) : 1;
                    for (int s = 0; s < spaces; s++) sb_addc(&outb, ' ');
                    col += spaces;
                } else {
                    sb_addc(&outb, c);
                    if (c == '\n') {
                        col = 0;
                        lead = 1;
                    } else {
                        col++;
                        if (c != ' ' && c != '\t') lead = 0;
                    }
                }
            }
            if (outb.len) {
                io_write(ws_io, 0, outb.data, outb.len);
                io_flush(ws_io);
                outb.len = 0;
            }
            if (ws_pipe_broken()) { status = 141; break; }
            if (ws_cancel_requested()) { status = 130; break; }
        }
        if (h != ws_io->in) fs_close(h);
        if (status == 141 || status == 130) break;
    }
    sb_free(&outb);
    tabstops_free(&ts);
    return status;
}
/* unexpand — 空格转制表符。
 * 用法：unexpand [-a] [-t 制表位列表] [--first-only] [文件...]
 * 要点：默认只转换行首空白；空白段（空格和已有制表符混合）按列范围整体
 * 规范化成制表符加剩余空格。
 */
int applet_unexpand(int argc, char **argv) {
    tabstops ts = {NULL, 0, 8};
    int all = 0, first_only = 0;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (strcmp(a, "--first-only") == 0) {
            first_only = 1;
            continue;
        }
        if (strcmp(a, "--all") == 0) {
            all = 1;
            continue;
        }
        if (strcmp(a, "--tabs") == 0 || strncmp(a, "--tabs=", 7) == 0 || strncmp(a, "-t", 2) == 0) {
            const char *v;
            if (a[0] == '-' && a[1] == '-')
                v = a[6] == '=' ? a + 7 : (i + 1 < argc ? argv[++i] : NULL);
            else
                v = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("unexpand: option requires an argument -- 't'\n");
                tabstops_free(&ts);
                return 1;
            }
            if (tabstops_parse(v, &ts) != 0) {
                errf("unexpand: invalid tab size: '%s'\n", v);
                return 1;
            }
            /* GNU：给了 -t 就不再只处理行首空白（--first-only 可以再关掉） */
            all = 1;
            continue;
        }
        if (strcmp(a, "-a") == 0) {
            all = 1;
            continue;
        }
        if (a[0] == '-' && a[1]) {
            errf("unexpand: invalid option -- '%s'\n", a + 1);
            tabstops_free(&ts);
            return 1;
        }
        break;
    }
    if (first_only) all = 0;
    int status = 0;
    strbuf outb;
    sb_init(&outb);
    int col = 0, in_run = 0, run_start = 0;
    int line_start = 1; /* leading blanks are converted even without -a */
    char buf[65536];
    int nfiles = argc - i;
    int first = nfiles ? i : 0;
    int last = nfiles ? argc : 1;
    for (int fi = first; fi < last; fi++) {
        const char *path = nfiles ? argv[fi] : "-";
        HANDLE h;
        if (fs_open_read(path, &h) < 0) {
            errf("unexpand: %s: %s\n", path, ws_strerror());
            status = 1;
            continue;
        }
        for (;;) {
            size_t got = 0;
            int rc = fs_read_chunk(h, buf, sizeof buf, &got);
            if (rc < 0) {
                errf("unexpand: %s: %s\n", path, ws_strerror());
                status = 1;
                break;
            }
            if (rc == 0) break;
            for (size_t k = 0; k < got; k++) {
                char c = buf[k];
                if ((c == ' ' || c == '\t') && (all || line_start)) {
                    if (!in_run) {
                        in_run = 1;
                        run_start = col;
                    }
                    if (c == ' ') {
                        col++;
                    } else {
                        int nxt = tabstops_next(&ts, col);
                        col = (nxt > col) ? nxt : col + 1;
                    }
                    continue;
                }
                if (in_run) {
                    tabstops_emit_run(&outb, &ts, run_start, col);
                    in_run = 0;
                }
                if (c == '\n') {
                    sb_addc(&outb, '\n');
                    col = 0;
                    line_start = 1;
                } else if (c == ' ' || c == '\t') {
                    /* 不可转换区域的空白原样保留，但仍要推进列号 */
                    sb_addc(&outb, c);
                    if (c == '\t') {
                        int nxt = tabstops_next(&ts, col);
                        col = (nxt > col) ? nxt : col + 1;
                    } else {
                        col++;
                    }
                } else {
                    sb_addc(&outb, c);
                    col++;
                    line_start = 0;
                }
            }
            if (outb.len) {
                io_write(ws_io, 0, outb.data, outb.len);
                io_flush(ws_io);
                outb.len = 0;
            }
            if (ws_pipe_broken()) { status = 141; break; }
            if (ws_cancel_requested()) { status = 130; break; }
        }
        if (h != ws_io->in) fs_close(h);
        if (status == 141 || status == 130) break;
    }
    if (in_run) tabstops_emit_run(&outb, &ts, run_start, col);
    if (outb.len) {
        io_write(ws_io, 0, outb.data, outb.len);
        io_flush(ws_io);
    }
    sb_free(&outb);
    tabstops_free(&ts);
    return status;
}
/* ------------------------------------------------- dos2unix / unix2dos */

static int convert_line_endings(const char *path_in, int to_unix) {
    HANDLE h;
    if (fs_open_read(path_in, &h) < 0) {
        errf("%s: %s: %s\n", to_unix ? "dos2unix" : "unix2dos", path_in, ws_strerror());
        return 1;
    }
    strbuf sb;
    sb_init(&sb);
    fs_read_all(h, &sb);
    if (h != ws_io->in) fs_close(h);
    strbuf outb;
    sb_init(&outb);
    for (size_t k = 0; k < sb.len; k++) {
        char c = sb.data[k];
        if (to_unix) {
            if (c != '\r') sb_addc(&outb, c);
        } else {
            if (c == '\n') sb_adds(&outb, "\r\n");
            else sb_addc(&outb, c);
        }
    }
    int rc = xwrite_str(path_in, outb.data ? outb.data : "", outb.len, 0);
    if (rc < 0) errf("%s: %s: %s\n", to_unix ? "dos2unix" : "unix2dos", path_in, ws_strerror());
    sb_free(&outb);
    sb_free(&sb);
    return rc < 0 ? 1 : 0;
}

/* dos2unix — CRLF 转 LF。
 * 用法：dos2unix [文件...]
 * 要点：只改行尾，其余字节原样保留。
 */
int applet_dos2unix(int argc, char **argv) {
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) { i++; break; }
        if (argv[i][0] == '-' && argv[i][1]) {
            if (argv[i][1] == '-') errf("dos2unix: unrecognized option '%s'\n", argv[i]);
            else errf("dos2unix: invalid option -- '%c'\n", argv[i][1]);
            return 1;
        }
        break;
    }
    if (i >= argc) {
        /* Stream stdin in chunks: strip CR bytes and flush each chunk so the
           converter can sit in a live pipeline or coprocess. */
        char buf[65536];
        strbuf outb;
        sb_init(&outb);
        for (;;) {
            size_t got = 0;
            int rc = fs_read_chunk(ws_io->in, buf, sizeof buf, &got);
            if (rc < 0) {
                errf("dos2unix: %s\n", ws_strerror());
                sb_free(&outb);
                return 1;
            }
            if (rc == 0) break;
            for (size_t k = 0; k < got; k++)
                if (buf[k] != '\r') sb_addc(&outb, buf[k]);
            if (outb.len) {
                io_write(ws_io, 0, outb.data, outb.len);
                io_flush(ws_io);
                outb.len = 0;
            }
            if (ws_pipe_broken()) { sb_free(&outb); return 141; }
            if (ws_cancel_requested()) { sb_free(&outb); return 130; }
        }
        sb_free(&outb);
        return 0;
    }
    int status = 0;
    for (; i < argc; i++) status |= convert_line_endings(argv[i], 1);
    return status;
}

/* unix2dos — LF 转 CRLF。
 * 用法：unix2dos [文件...]
 * 要点：只改行尾，其余字节不动。
 */
int applet_unix2dos(int argc, char **argv) {
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) { i++; break; }
        if (argv[i][0] == '-' && argv[i][1]) {
            if (argv[i][1] == '-') errf("unix2dos: unrecognized option '%s'\n", argv[i]);
            else errf("unix2dos: invalid option -- '%c'\n", argv[i][1]);
            return 1;
        }
        break;
    }
    if (i >= argc) {
        /* Stream stdin in chunks; `prev` carries the previous input byte across
           chunk boundaries so a CR at the end of one chunk still suppresses
           the CR of a following LF. */
        char buf[65536];
        int prev = -1;
        strbuf outb;
        sb_init(&outb);
        for (;;) {
            size_t got = 0;
            int rc = fs_read_chunk(ws_io->in, buf, sizeof buf, &got);
            if (rc < 0) {
                errf("unix2dos: %s\n", ws_strerror());
                sb_free(&outb);
                return 1;
            }
            if (rc == 0) break;
            for (size_t k = 0; k < got; k++) {
                unsigned char c = (unsigned char)buf[k];
                if (c == '\n' && prev != '\r') sb_adds(&outb, "\r\n");
                else sb_addc(&outb, (char)c);
                prev = c;
            }
            if (outb.len) {
                io_write(ws_io, 0, outb.data, outb.len);
                io_flush(ws_io);
                outb.len = 0;
            }
            if (ws_pipe_broken()) { sb_free(&outb); return 141; }
            if (ws_cancel_requested()) { sb_free(&outb); return 130; }
        }
        sb_free(&outb);
        return 0;
    }
    int status = 0;
    for (; i < argc; i++) status |= convert_line_endings(argv[i], 0);
    return status;
}
