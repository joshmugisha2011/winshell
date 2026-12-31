/* ============================================================================
 * extra.c — 文本排版与批处理类 applet
 *
 * 包含：column、comm、fmt、hexdump、paste、xargs。
 *
 * 注意点
 *   - xargs 的引号/反斜杠解析必须与 GNU 一致：默认按空白切分、支持单双引号
 *     与反斜杠转义，-0 与 -d 则完全不做引号处理；
 *   - fmt 按 GNU coreutils fmt.c 的代价模型（行宽偏差、相邻行差、行数、标点与
 *     孤寡行代价）做动态规划断行；
 *   - column/comm 需要先把输入读完才能对齐，内存占用与输入成正比。
 * ==========================================================================*/
#include "shell.h"
#include <ctype.h>
#include <limits.h>

/* ------------------------------------------------------------------ xargs */

#define XARGS_MAX_LINE 30000 /* Windows CreateProcess 命令行上限 32767，留余量 */
#define XARGS_MAX_NUM  100000000L

/* single-quote a word for the shell parser: ' -> '\'' */
static void sh_quote(strbuf *b, const char *s) {
    sb_addc(b, '\'');
    for (const char *p = s; *p; p++) {
        if (*p == '\'') sb_adds(b, "'\\''");
        else sb_addc(b, *p);
    }
    sb_addc(b, '\'');
}

static size_t xargs_quote_len(const char *s) {
    size_t n = 2;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        n += (*p == '\'') ? 4 : 1;
    return n;
}

typedef struct {
    HANDLE h;
    int own;
    const char *name;
    unsigned char buf[65536];
    size_t len, pos;
    int eof;
} xr_reader;

typedef struct {
    int raw_mode;           /* -0 或 -d：按单字节分隔，不做引号/转义 */
    int delim;
    int line_max;           /* -L/-l：每条命令最多 N 个物理行 */
    int batch;              /* -n：每条命令最多 N 个参数 */
    int max_chars;          /* -s 或 Windows 安全默认上限 */
    int exit_on_size;       /* -x */
    int verbose;            /* -t */
    int run_empty;          /* 默认 1；-r 置 0 */
    const char *repl;       /* -I/-i */
    const char *eof_str;    /* -E */
    const char *infile;     /* -a */
    strvec base;
    strbuf base_line;
    strbuf cmd;
    size_t cmd_len;
    size_t batch_count;
    int status;
    int stop_read;
    int fatal;
    int ran_any;
    int items_seen;
    int saw_lines;
    int line_count;
    strbuf line_chunk;
} xargs_ctx;

static int xr_fill(xr_reader *r) {
    if (r->pos < r->len) return 1;
    if (r->eof) return 0;
    size_t got = 0;
    int rc = fs_read_chunk(r->h, r->buf, sizeof r->buf, &got);
    if (rc < 0) {
        r->eof = 1;
        return -1;
    }
    if (rc == 0) {
        r->eof = 1;
        return 0;
    }
    r->len = got;
    r->pos = 0;
    return 1;
}

static void xargs_exec_line(xargs_ctx *x, const char *line) {
    if (x->fatal) return;
    if (x->verbose) errf("%s\n", line);
    int st = g_shell ? shell_exec_line(g_shell, line) : 127;
    x->ran_any = 1;
    if (st == 127) {
        x->status = 127;
        x->stop_read = 1;
        x->fatal = 1;
    } else if (st == 255) {
        x->status = 124;
        x->stop_read = 1;
        x->fatal = 1;
    } else if (st != 0) {
        if (x->status == 0 || x->status == 123) x->status = 123;
    }
}

static void xargs_reset_cmd(xargs_ctx *x) {
    sb_reset(&x->cmd);
    sb_add(&x->cmd, x->base_line.data ? x->base_line.data : "", x->base_line.len);
    x->cmd_len = x->base_line.len;
    x->batch_count = 0;
}

static void xargs_flush(xargs_ctx *x) {
    if (x->fatal || x->batch_count == 0) return;
    xargs_exec_line(x, sb_cstr(&x->cmd));
    xargs_reset_cmd(x);
}

static void xargs_run_repl_line(xargs_ctx *x, const char *item) {
    strbuf line, piece;
    sb_init(&line);
    sb_init(&piece);
    for (size_t i = 0; i < x->base.count; i++) {
        if (i) sb_addc(&line, ' ');
        const char *s = x->base.items[i];
        if (!strstr(s, x->repl)) {
            sh_quote(&line, s);
            continue;
        }
        sb_reset(&piece);
        for (const char *p = s; *p;) {
            const char *hit = strstr(p, x->repl);
            if (!hit) {
                sb_adds(&piece, p);
                break;
            }
            sb_add(&piece, p, (size_t)(hit - p));
            sb_adds(&piece, item);
            p = hit + strlen(x->repl);
        }
        sh_quote(&line, sb_cstr(&piece));
    }
    if (x->max_chars > 0 && line.len > (size_t)x->max_chars) {
        errf("xargs: cannot fit single argument within argument list size limit\n");
        x->status = 1;
        x->stop_read = 1;
        x->fatal = 1;
    } else {
        xargs_exec_line(x, sb_cstr(&line));
    }
    sb_free(&piece);
    sb_free(&line);
}

static void xargs_add_item(xargs_ctx *x, const char *item) {
    if (x->stop_read || x->fatal) return;
    if (x->eof_str && *x->eof_str && strcmp(item, x->eof_str) == 0) {
        x->stop_read = 1;
        return;
    }
    x->items_seen++;
    if (x->repl) {
        xargs_run_repl_line(x, item);
        return;
    }
    size_t ql = xargs_quote_len(item);
    for (;;) {
        size_t add = 1 + ql; /* cmd 从 base_line 开始，第一项前也要有空格 */
        if (x->max_chars <= 0 || x->cmd_len + add <= (size_t)x->max_chars) {
            sb_addc(&x->cmd, ' ');
            sh_quote(&x->cmd, item);
            x->cmd_len += add;
            x->batch_count++;
            break;
        }
        if (x->batch_count == 0) {
            errf("xargs: cannot fit single argument within argument list size limit\n");
            x->status = 1;
            x->stop_read = 1;
            x->fatal = 1;
            return;
        }
        if (x->exit_on_size) {
            errf("xargs: argument line too long\n");
            x->status = 1;
            x->stop_read = 1;
            x->fatal = 1;
            return;
        }
        xargs_flush(x);
        if (x->stop_read || x->fatal) return;
    }
    if (x->batch > 0 && (int)x->batch_count >= x->batch) xargs_flush(x);
}

typedef struct {
    strbuf tok;
    int has_tok;
    char quote;
    int pending_esc;
} xp_state;

static void xp_init(xp_state *p) {
    memset(p, 0, sizeof(*p));
    sb_init(&p->tok);
}

static void xp_free(xp_state *p) { sb_free(&p->tok); }

static void xargs_default_feed(xargs_ctx *x, xp_state *p, const char *data, size_t len) {
    for (size_t i = 0; i < len && !x->stop_read && !x->fatal; i++) {
        unsigned char ch = (unsigned char)data[i];
        if (p->pending_esc) {
            sb_addc(&p->tok, (char)ch);
            p->has_tok = 1;
            p->pending_esc = 0;
            continue;
        }
        if (p->quote) {
            if (ch == (unsigned char)p->quote) p->quote = 0;
            else {
                sb_addc(&p->tok, (char)ch);
                p->has_tok = 1;
            }
            continue;
        }
        if (ch == '\'' || ch == '"') {
            p->quote = (char)ch;
            continue;
        }
        if (ch == '\\') {
            p->pending_esc = 1;
            continue;
        }
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') {
            if (p->has_tok) {
                xargs_add_item(x, sb_cstr(&p->tok));
                sb_reset(&p->tok);
                p->has_tok = 0;
            }
            continue;
        }
        sb_addc(&p->tok, (char)ch);
        p->has_tok = 1;
    }
}

static void xargs_default_end(xargs_ctx *x, xp_state *p) {
    if (p->pending_esc) {
        sb_addc(&p->tok, '\\');
        p->has_tok = 1;
        p->pending_esc = 0;
    }
    if (p->has_tok && !x->stop_read && !x->fatal) {
        xargs_add_item(x, sb_cstr(&p->tok));
    }
    sb_reset(&p->tok);
    p->has_tok = 0;
    p->quote = 0;
}

static void xargs_process_line_chunk(xargs_ctx *x) {
    if (!x->stop_read && !x->fatal && x->line_chunk.len > 0) {
        xp_state p;
        xp_init(&p);
        xargs_default_feed(x, &p, x->line_chunk.data ? x->line_chunk.data : "", x->line_chunk.len);
        if (!x->stop_read && !x->fatal) xargs_default_end(x, &p);
        xp_free(&p);
    }
    sb_reset(&x->line_chunk);
    x->line_count = 0;
    if (!x->stop_read && !x->fatal) xargs_flush(x);
}

static void xargs_handle_text_line(xargs_ctx *x, strbuf *line) {
    if (line->len > 0 && line->data[line->len - 1] == '\r') {
        line->len--;
        line->data[line->len] = 0;
    }
    if (x->repl) {
        size_t a = 0, b = line->len;
        while (a < b && (line->data[a] == ' ' || line->data[a] == '\t')) a++;
        while (b > a && (line->data[b - 1] == ' ' || line->data[b - 1] == '\t')) b--;
        if (b > a) {
            char *tmp = xstrndup(line->data + a, b - a);
            xargs_add_item(x, tmp);
            xfree(tmp);
        }
    } else if (x->line_max > 0) {
        x->saw_lines = 1;
        if (x->line_count > 0) sb_addc(&x->line_chunk, ' ');
        sb_add(&x->line_chunk, line->data ? line->data : "", line->len);
        x->line_count++;
        if (x->line_count >= x->line_max) xargs_process_line_chunk(x);
    }
}

static int xargs_read_error(xargs_ctx *x, xr_reader *r) {
    errf("xargs: %s: %s\n", r->name ? r->name : "-", ws_strerror());
    x->status = 1;
    x->stop_read = 1;
    x->fatal = 1;
    return -1;
}

static void xargs_run_record_mode(xargs_ctx *x, xr_reader *r) {
    strbuf item;
    sb_init(&item);
    for (;;) {
        if (ws_cancel_requested()) { x->status = 130; x->stop_read = 1; x->fatal = 1; break; }
        int fr = xr_fill(r);
        if (fr < 0) { xargs_read_error(x, r); break; }
        if (fr == 0) break;
        while (r->pos < r->len && !x->stop_read && !x->fatal) {
            unsigned char ch = r->buf[r->pos++];
            if ((int)ch == x->delim) {
                if (item.len > 0) {
                    xargs_add_item(x, sb_cstr(&item));
                    sb_reset(&item);
                }
            } else {
                sb_addc(&item, (char)ch);
            }
        }
        if (x->stop_read || x->fatal) break;
    }
    if (!x->stop_read && !x->fatal && item.len > 0) xargs_add_item(x, sb_cstr(&item));
    sb_free(&item);
}

static void xargs_run_line_mode(xargs_ctx *x, xr_reader *r) {
    strbuf line;
    sb_init(&line);
    for (;;) {
        if (ws_cancel_requested()) { x->status = 130; x->stop_read = 1; x->fatal = 1; break; }
        int fr = xr_fill(r);
        if (fr < 0) { xargs_read_error(x, r); break; }
        if (fr == 0) break;
        while (r->pos < r->len && !x->stop_read && !x->fatal) {
            unsigned char ch = r->buf[r->pos++];
            if (ch == '\n') {
                xargs_handle_text_line(x, &line);
                sb_reset(&line);
            } else {
                sb_addc(&line, (char)ch);
            }
        }
        if (x->stop_read || x->fatal) break;
    }
    if (!x->stop_read && !x->fatal && line.len > 0) xargs_handle_text_line(x, &line);
    if (!x->stop_read && !x->fatal && x->line_max > 0 && !x->repl && x->line_count > 0)
        xargs_process_line_chunk(x);
    sb_free(&line);
}

static void xargs_run_default_mode(xargs_ctx *x, xr_reader *r) {
    xp_state p;
    xp_init(&p);
    for (;;) {
        if (ws_cancel_requested()) { x->status = 130; x->stop_read = 1; x->fatal = 1; break; }
        int fr = xr_fill(r);
        if (fr < 0) { xargs_read_error(x, r); break; }
        if (fr == 0) break;
        xargs_default_feed(x, &p, (const char *)(r->buf + r->pos), r->len - r->pos);
        r->pos = r->len;
        if (x->stop_read || x->fatal) break;
    }
    if (!x->stop_read && !x->fatal) xargs_default_end(x, &p);
    xp_free(&p);
}

static void xargs_finish(xargs_ctx *x) {
    if (x->repl || x->fatal) return;
    if (x->batch_count > 0) {
        xargs_flush(x);
        return;
    }
    if (!x->ran_any && x->run_empty && !x->saw_lines) {
        xargs_exec_line(x, sb_cstr(&x->base_line));
    }
}

static int xargs_num(const char *opt, const char *v, long lo, long *out) {
    if (!v || !*v) {
        errf("xargs: invalid number \"%s\" for -%s option\n", v ? v : "", opt);
        return -1;
    }
    errno = 0;
    char *end = NULL;
    long val = strtol(v, &end, 10);
    if (errno == ERANGE || !end || *end || end == v || val > XARGS_MAX_NUM) {
        errf("xargs: invalid number \"%s\" for -%s option\n", v, opt);
        return -1;
    }
    if (val < lo) {
        errf("xargs: value %ld for -%s option should be >= %ld\n", val, opt, lo);
        return -1;
    }
    *out = val;
    return 0;
}

static int xargs_decode_delim(const char *v, int *out) {
    if (!v || !*v) return -1;
    const unsigned char *p = (const unsigned char *)v;
    int ch = 0;
    if (*p != '\\') {
        if (p[1]) return -1;
        *out = p[0];
        return 0;
    }
    p++;
    if (!*p) return -1;
    switch (*p) {
    case 'a': ch = '\a'; p++; break;
    case 'b': ch = '\b'; p++; break;
    case 'f': ch = '\f'; p++; break;
    case 'n': ch = '\n'; p++; break;
    case 'r': ch = '\r'; p++; break;
    case 't': ch = '\t'; p++; break;
    case 'v': ch = '\v'; p++; break;
    case '\\': ch = '\\'; p++; break;
    case 'x': {
        p++;
        int val = 0, digits = 0;
        while (*p && isxdigit(*p) && digits < 2) {
            val = val * 16 + (isdigit(*p) ? (*p - '0') : (tolower(*p) - 'a' + 10));
            p++;
            digits++;
        }
        if (!digits) return -1;
        ch = val;
        break;
    }
    default:
        if (*p >= '0' && *p <= '7') {
            int val = 0, digits = 0;
            while (*p >= '0' && *p <= '7' && digits < 3) {
                val = val * 8 + (*p - '0');
                p++;
                digits++;
            }
            ch = val & 0xff;
        } else {
            return -1;
        }
        break;
    }
    if (*p) return -1;
    *out = ch;
    return 0;
}

static int xargs_apply_opt(xargs_ctx *x, char opt, const char *val) {
    long v = 0;
    switch (opt) {
    case '0': x->raw_mode = 1; x->delim = 0; return 0;
    case 'r': x->run_empty = 0; return 0;
    case 'x': x->exit_on_size = 1; return 0;
    case 't': x->verbose = 1; return 0;
    case 'n':
        if (xargs_num("n", val, 1, &v) < 0) return -1;
        x->batch = (int)v;
        return 0;
    case 'L':
        if (xargs_num("L", val, 1, &v) < 0) return -1;
        x->line_max = (int)v;
        return 0;
    case 'l':
        if (!val) val = "1";
        if (xargs_num("L", val, 1, &v) < 0) return -1;
        x->line_max = (int)v;
        return 0;
    case 'I':
        if (!val || !*val) {
            errf("xargs: option requires an argument -- I\n");
            return -1;
        }
        x->repl = val;
        return 0;
    case 'i':
        x->repl = (val && *val) ? val : "{}";
        return 0;
    case 'a': x->infile = val; return 0;
    case 'd': {
        int d = 0;
        if (xargs_decode_delim(val, &d) < 0) {
            errf("xargs: Invalid input delimiter specification %s\n", val ? val : "");
            return -1;
        }
        x->raw_mode = 1;
        x->delim = d;
        return 0;
    }
    case 'E': x->eof_str = val; return 0;
    case 'P':
        if (xargs_num("P", val, 0, &v) < 0) return -1;
        return 0;
    case 's':
        if (xargs_num("s", val, 1, &v) < 0) return -1;
        x->max_chars = v > XARGS_MAX_LINE ? XARGS_MAX_LINE : (int)v;
        return 0;
    default:
        return -1;
    }
}

static int xargs_parse_opts(xargs_ctx *x, int argc, char **argv, int *first_operand) {
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (a[0] != '-' || !a[1]) break;
        if (a[1] == '-') {
            const char *name = a + 2;
            const char *eq = strchr(name, '=');
            size_t nlen = eq ? (size_t)(eq - name) : strlen(name);
            const char *val = eq ? eq + 1 : NULL;
            #define XLONG(s) (nlen == strlen(s) && strncmp(name, s, nlen) == 0)
            if (XLONG("null")) {
                if (val) { errf("xargs: option '--null' doesn't allow an argument\n"); return 1; }
                if (xargs_apply_opt(x, '0', NULL) < 0) return 1;
            } else if (XLONG("no-run-if-empty")) {
                if (val) { errf("xargs: option '--no-run-if-empty' doesn't allow an argument\n"); return 1; }
                xargs_apply_opt(x, 'r', NULL);
            } else if (XLONG("verbose")) {
                if (val) { errf("xargs: option '--verbose' doesn't allow an argument\n"); return 1; }
                xargs_apply_opt(x, 't', NULL);
            } else if (XLONG("exit")) {
                if (val) { errf("xargs: option '--exit' doesn't allow an argument\n"); return 1; }
                xargs_apply_opt(x, 'x', NULL);
            } else if (XLONG("max-args") || XLONG("max-lines") || XLONG("max-procs") ||
                       XLONG("max-chars") || XLONG("arg-file") || XLONG("delimiter") ||
                       XLONG("eof") || XLONG("replace")) {
                char opt = 0;
                if (XLONG("max-args")) opt = 'n';
                else if (XLONG("max-lines")) { opt = 'L'; if (!val) val = "1"; }
                else if (XLONG("max-procs")) opt = 'P';
                else if (XLONG("max-chars")) opt = 's';
                else if (XLONG("arg-file")) opt = 'a';
                else if (XLONG("delimiter")) opt = 'd';
                else if (XLONG("eof")) opt = 'E';
                else if (XLONG("replace")) { opt = 'I'; if (!val) val = "{}"; }
                if (!val) {
                    if (opt == 'I' && XLONG("replace")) val = "{}";
                    else if (i + 1 < argc) val = argv[++i];
                    else {
                        errf("xargs: option '--%s' requires an argument\n", name);
                        return 1;
                    }
                }
                if (xargs_apply_opt(x, opt, val) < 0) return 1;
            } else {
                errf("xargs: unknown option -- %.*s\n", (int)nlen, name);
                return 1;
            }
            #undef XLONG
            continue;
        }
        for (int p = 1; a[p];) {
            char c = a[p];
            if (c == '0' || c == 'r' || c == 'x' || c == 't') {
                xargs_apply_opt(x, c, NULL);
                p++;
                continue;
            }
            if (c == 'l' || c == 'i') {
                const char *val = a[p + 1] ? a + p + 1 : NULL;
                if (xargs_apply_opt(x, c, val) < 0) return 1;
                break;
            }
            if (strchr("nLIadEPs", c)) {
                const char *val = NULL;
                if (a[p + 1]) val = a + p + 1;
                else if (i + 1 < argc) val = argv[++i];
                else {
                    errf("xargs: option requires an argument -- %c\n", c);
                    return 1;
                }
                if (xargs_apply_opt(x, c, val) < 0) return 1;
                break;
            }
            errf("xargs: unknown option -- %c\n", c);
            return 1;
        }
    }
    *first_operand = i;
    return 0;
}

/* xargs — 由输入流构造命令行，逐项/逐批实时执行。
 * 用法：xargs [-0] [-d C] [-n N|-L N|-I 串] [-s N] [-E 串] [-r] [-a 文件] 命令...
 * 要点：默认按空白分词并处理引号与反斜杠；默认每批不超过 Windows 安全命令行长度；
 *       -n/-L/-I 到达边界即刻执行，不等待 EOF，内存与输入规模无关。
 */
int applet_xargs(int argc, char **argv) {
    xargs_ctx x;
    memset(&x, 0, sizeof x);
    x.max_chars = XARGS_MAX_LINE;
    x.run_empty = 1;
    sv_init(&x.base);
    sb_init(&x.base_line);
    sb_init(&x.cmd);
    sb_init(&x.line_chunk);
    int first = 1;
    if (xargs_parse_opts(&x, argc, argv, &first) != 0) {
        sv_free(&x.base);
        sb_free(&x.base_line);
        sb_free(&x.cmd);
        sb_free(&x.line_chunk);
        return 1;
    }
    if (first < argc) {
        for (int k = first; k < argc; k++) sv_push(&x.base, argv[k]);
    } else {
        sv_push(&x.base, "echo");
    }
    if (x.repl) {
        x.line_max = 0;
        x.batch = 0;
    } else if (x.line_max > 0) {
        x.batch = 0;
    }
    if (x.raw_mode) x.eof_str = NULL; /* -E 对 -0/-d 无效（GNU 行为） */
    sb_reset(&x.base_line);
    for (size_t i = 0; i < x.base.count; i++) {
        if (i) sb_addc(&x.base_line, ' ');
        sh_quote(&x.base_line, x.base.items[i]);
    }
    if (x.max_chars > 0 && x.base_line.len > (size_t)x.max_chars) {
        errf("xargs: cannot fit single argument within argument list size limit\n");
        sv_free(&x.base);
        sb_free(&x.base_line);
        sb_free(&x.cmd);
        sb_free(&x.line_chunk);
        return 1;
    }
    xargs_reset_cmd(&x);
    xr_reader r;
    memset(&r, 0, sizeof r);
    if (x.infile && strcmp(x.infile, "-") != 0) {
        if (fs_open_read(x.infile, &r.h) < 0) {
            errf("xargs: %s: %s\n", x.infile, ws_strerror());
            sv_free(&x.base);
            sb_free(&x.base_line);
            sb_free(&x.cmd);
            sb_free(&x.line_chunk);
            return 1;
        }
        r.own = 1;
        r.name = x.infile;
    } else {
        r.h = ws_io->in;
        r.own = 0;
        r.name = x.infile ? x.infile : "-";
    }
    if (x.repl || x.line_max > 0) xargs_run_line_mode(&x, &r);
    else if (x.raw_mode) xargs_run_record_mode(&x, &r);
    else xargs_run_default_mode(&x, &r);
    if (r.own && r.h) fs_close(r.h);
    xargs_finish(&x);
    int status = x.status;
    sv_free(&x.base);
    sb_free(&x.base_line);
    sb_free(&x.cmd);
    sb_free(&x.line_chunk);
    return status;
}
/* ------------------------------------------------------------------ paste / comm shared record readers */

static int read_nul_record(text_reader *r, strbuf *line) {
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

static int read_record(text_reader *r, int zero, strbuf *line) {
    if (zero) return read_nul_record(r, line);
    return text_reader_line(r, line, NULL);
}

/* ------------------------------------------------------------------ paste */

/* decode the -d list: \t \n \0 \\ are understood, everything else is literal */
static char *paste_delims(const char *spec, size_t *len) {
    strbuf b;
    sb_init(&b);
    for (const char *p = spec; *p; p++) {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 't': sb_addc(&b, '\t'); break;
            case 'n': sb_addc(&b, '\n'); break;
            case '0': sb_addc(&b, 0); break;
            case '\\': sb_addc(&b, '\\'); break;
            default: sb_addc(&b, *p); break;
            }
        } else {
            sb_addc(&b, *p);
        }
    }
    if (!b.len) sb_addc(&b, 0);
    *len = b.len;
    return sb_steal(&b);
}

static char paste_delim_at(const char *delims, size_t len, size_t pos) {
    return delims[pos % len];
}

typedef struct {
    const char *path;
    HANDLE h;
    int is_stdin;
    int eof;
    int has_line;
    text_reader r;
    strbuf line;
} paste_stream;

static int paste_read_stream(paste_stream *s, text_reader *stdin_r, int zero) {
    if (s->eof) { s->has_line = 0; return 0; }
    text_reader *r = s->is_stdin ? stdin_r : &s->r;
    int rc = read_record(r, zero, &s->line);
    if (rc <= 0) {
        s->eof = 1;
        s->has_line = 0;
        return rc;
    }
    s->has_line = 1;
    return 1;
}


/* paste — 按行或按文件把多个输入流合并成表格。
 * 用法：paste [-d 分隔符] [-s] [-z] [文件...]
 * 要点：并行模式逐行流式读取全部操作数，某文件先结束时用空字段补齐；
 *       串行模式按操作数顺序逐个流式读完，多个 "-" 共享标准输入但串行时
 *       第一个 "-" 会读到 EOF，后续 "-" 只剩空行（GNU 行为）。
 */
int applet_paste(int argc, char **argv) {
    const char *spec = "\t";
    char *delims = NULL;
    size_t ndelim = 1;
    int serial = 0, zero = 0, i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] == '-') {
            if (strcmp(argv[i], "--") == 0) {
                i++;
                break;
            }
            if (strcmp(argv[i], "--serial") == 0) {
                serial = 1;
                continue;
            }
            if (strcmp(argv[i], "--zero-terminated") == 0) {
                zero = 1;
                continue;
            }
            if (strcmp(argv[i], "--delimiters") == 0) {
                if (i + 1 >= argc) {
                    errf("paste: option '--delimiters' requires an argument\n");
                    return 1;
                }
                spec = argv[++i];
                continue;
            }
            if (strncmp(argv[i], "--delimiters=", 13) == 0) {
                spec = argv[i] + 13;
                continue;
            }
            errf("paste: unrecognized option '%s'\n", argv[i]);
            return 1;
        }
        if (argv[i][0] == '-' && argv[i][1]) {
            /* 支持 -sd'-,' 这类合并写法 */
            for (const char *q = argv[i] + 1; *q; q++) {
                if (*q == 's') {
                    serial = 1;
                    continue;
                }
                if (*q == 'z') {
                    zero = 1;
                    continue;
                }
                if (*q == 'd') {
                    const char *v = q[1] ? q + 1 : (i + 1 < argc ? argv[++i] : NULL);
                    if (!v) {
                        errf("paste: option requires an argument -- 'd'\n");
                        return 1;
                    }
                    spec = v;
                    break;
                }
                errf("paste: invalid option -- '%c'\n", *q);
                return 1;
            }
            continue;
        }
        break;
    }
    delims = paste_delims(spec, &ndelim);
    if (ndelim == 0) ndelim = 1;

    int nfiles = argc - i > 0 ? argc - i : 1;
    int status = 0;
    paste_stream *ss = (paste_stream *)xcalloc((size_t)nfiles, sizeof(paste_stream));
    text_reader stdin_r;
    int have_stdin = 0;
    for (int k = 0; k < nfiles; k++) {
        ss[k].path = (i + k < argc) ? argv[i + k] : "-";
        sb_init(&ss[k].line);
        if (strcmp(ss[k].path, "-") == 0) {
            ss[k].is_stdin = 1;
            have_stdin = 1;
            continue;
        }
        if (fs_open_read(ss[k].path, &ss[k].h) < 0) {
            errf("paste: %s: %s\n", ss[k].path, ws_strerror());
            status = 1;
            goto paste_done;
        }
        text_reader_init(&ss[k].r, ss[k].h);
    }
    if (have_stdin) text_reader_init(&stdin_r, ws_io->in);

    if (serial) {
        for (int k = 0; k < nfiles && status == 0; k++) {
            size_t pos = 0;
            int first = 1;
            for (;;) {
                int rc = paste_read_stream(&ss[k], &stdin_r, zero);
                if (rc < 0) {
                    errf("paste: %s: %s\n", ss[k].path, ws_strerror());
                    status = 1;
                    break;
                }
                if (rc == 0) break;
                if (!first) {
                    char d = paste_delim_at(delims, ndelim, pos++);
                    if (d) io_write(ws_io, 0, &d, 1);
                }
                if (ss[k].line.len) io_write(ws_io, 0, ss[k].line.data, ss[k].line.len);
                first = 0;
            }
            if (status == 0) {
                char eol = zero ? '\0' : '\n';
                io_write(ws_io, 0, &eol, 1);
                io_flush(ws_io);
                if (ws_pipe_broken()) status = 141;
                else if (ws_cancel_requested()) status = 130;
            }
        }
    } else {
        strbuf outb;
        sb_init(&outb);
        for (;;) {
            int any = 0;
            for (int k = 0; k < nfiles; k++) {
                int rc = paste_read_stream(&ss[k], &stdin_r, zero);
                if (rc < 0) {
                    errf("paste: %s: %s\n", ss[k].path, ws_strerror());
                    status = 1;
                    break;
                }
                if (rc > 0) any = 1;
            }
            if (status != 0) break;
            if (!any) break;
            sb_reset(&outb);
            for (int k = 0; k < nfiles; k++) {
                if (k) {
                    char d = paste_delim_at(delims, ndelim, (size_t)(k - 1));
                    if (d) sb_addc(&outb, d);
                }
                if (ss[k].has_line && ss[k].line.len)
                    sb_add(&outb, ss[k].line.data, ss[k].line.len);
            }
            sb_addc(&outb, zero ? '\0' : '\n');
            io_write(ws_io, 0, outb.data ? outb.data : "", outb.len);
            io_flush(ws_io);
            if (ws_pipe_broken()) { status = 141; break; }
            if (ws_cancel_requested()) { status = 130; break; }
        }
        sb_free(&outb);
    }
paste_done:
    for (int k = 0; k < nfiles; k++) {
        if (!ss[k].is_stdin && ss[k].h) fs_close(ss[k].h);
        sb_free(&ss[k].line);
    }
    xfree(ss);
    xfree(delims);
    return status;
}

/* comm — 比较两个已排序文件的三列。逐行流式读取，不把整个文件载入内存。 */

typedef struct {
    const char *path;
    int fileno;
    HANDLE h;
    int is_stdin;
    int eof;
    int have_prev;
    int warned;
    text_reader r;
    strbuf line;
    strbuf prev;
} comm_stream;

static void comm_stream_free(comm_stream *s) {
    if (s->h && !s->is_stdin) fs_close(s->h);
    sb_free(&s->line);
    sb_free(&s->prev);
}

static int comm_stream_open(comm_stream *s, const char *path, int fileno) {
    memset(s, 0, sizeof(*s));
    s->path = path;
    s->fileno = fileno;
    sb_init(&s->line);
    sb_init(&s->prev);
    if (strcmp(path, "-") == 0) {
        s->h = ws_io->in;
        s->is_stdin = 1;
    } else if (fs_open_read(path, &s->h) < 0) {
        errf("comm: %s: %s\n", path, ws_strerror());
        sb_free(&s->line);
        sb_free(&s->prev);
        return -1;
    }
    text_reader_init(&s->r, s->h);
    return 0;
}

/* 读下一行；check_active 为真时与上一行比较检测逆序。
   abort_disorder 为真（--check-order）时发现逆序立即返回 -2 由调用方中止；
   默认模式只警告并置 order_bad（每文件一次），末尾再汇总报 input 未排序。 */
static int comm_stream_read(comm_stream *s, int zero, int check_active,
                            int abort_disorder, int *order_bad) {
    if (s->eof) return 0;
    int rc = read_record(&s->r, zero, &s->line);
    if (rc < 0) {
        errf("comm: %s: %s\n", s->path, ws_strerror());
        s->eof = 1;
        return -1;
    }
    if (rc == 0) {
        s->eof = 1;
        return 0;
    }
    if (check_active && s->have_prev &&
        strcmp(s->prev.data ? s->prev.data : "", s->line.data ? s->line.data : "") > 0) {
        if (abort_disorder) {
            errf("comm: file %d is not in sorted order\n", s->fileno);
            return -2;
        }
        if (!s->warned) {
            errf("comm: file %d is not in sorted order\n", s->fileno);
            s->warned = 1;
        }
        if (order_bad) *order_bad = 1;
    }
    s->have_prev = 1;
    sb_reset(&s->prev);
    sb_add(&s->prev, s->line.data ? s->line.data : "", s->line.len);
    return 1;
}

static int comm_emit(strbuf *outb, const char *data, size_t len, int pads,
                     const char *delim, int zero) {
    sb_reset(outb);
    for (int t = 0; t < pads; t++) sb_adds(outb, delim);
    if (len) sb_add(outb, data, len);
    sb_addc(outb, zero ? '\0' : '\n');
    io_write(ws_io, 0, outb->data ? outb->data : "", outb->len);
    io_flush(ws_io);
    if (ws_pipe_broken()) return -1;
    if (ws_cancel_requested()) return 1;
    return 0;
}

int applet_comm(int argc, char **argv) {
    int show[3] = {1, 1, 1};
    const char *outdelim = "\t";
    int zero = 0, total = 0;
    int order_mode = 0; /* 1=--check-order, -1=--nocheck-order, 0=GNU 默认 */
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) break;
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (a[0] == '-' && a[1] == '-') {
            if (strcmp(a, "--total") == 0) { total = 1; continue; }
            if (strcmp(a, "--check-order") == 0) { order_mode = 1; continue; }
            if (strcmp(a, "--nocheck-order") == 0) { order_mode = -1; continue; }
            if (strcmp(a, "--zero-terminated") == 0) { zero = 1; continue; }
            if (strncmp(a, "--output-delimiter=", 19) == 0) {
                outdelim = a + 19;
                continue;
            }
            if (strcmp(a, "--output-delimiter") == 0) {
                if (i + 1 >= argc) {
                    errf("comm: option '--output-delimiter' requires an argument\n");
                    return 1;
                }
                outdelim = argv[++i];
                continue;
            }
            errf("comm: unrecognized option '%s'\n", a);
            return 1;
        }
        for (const char *p = a + 1; *p; p++) {
            if (*p == '1') show[0] = 0;
            else if (*p == '2') show[1] = 0;
            else if (*p == '3') show[2] = 0;
            else if (*p == 'z') zero = 1;
            else {
                errf("comm: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    if (argc - i < 2) {
        errf("comm: missing operand\n");
        return 1;
    }
    if (argc - i > 2) {
        errf("comm: extra operand '%s'\n", argv[i + 2]);
        return 1;
    }

    comm_stream A, B;
    if (comm_stream_open(&A, argv[i], 1) < 0) return 1;
    if (comm_stream_open(&B, argv[i + 1], 2) < 0) {
        comm_stream_free(&A);
        return 1;
    }
    strbuf outb;
    sb_init(&outb);
    size_t counts[3] = {0, 0, 0};
    int status = 0, diverged = 0, order_bad = 0, abort_now = 0;
    int check_active = (order_mode == 1) ? 1 : 0;
    int abort_disorder = (order_mode == 1);
    int ha = 0, hb = 0;
    /* 初次读取；默认模式在发现不可配对行前不检查顺序（与 GNU 一致，全配对时
       即使输入无序也不报）。 */
    ha = comm_stream_read(&A, zero, check_active, abort_disorder, &order_bad);
    if (ha == 1 || ha == 0)
        hb = comm_stream_read(&B, zero, check_active, abort_disorder, &order_bad);
    if (ha < 0 || hb < 0) {
        status = 1;
        goto comm_done;
    }
    int pad2 = show[0] ? 1 : 0;
    int pad3 = (show[0] ? 1 : 0) + (show[1] ? 1 : 0);
    while (ha > 0 || hb > 0) {
        int cmp;
        if (ha <= 0) cmp = 1;
        else if (hb <= 0) cmp = -1;
        else cmp = strcmp(A.line.data ? A.line.data : "", B.line.data ? B.line.data : "");
        if (cmp != 0) diverged = 1;
        if (order_mode == 0 && diverged) check_active = 1;
        if (cmp < 0) {
            counts[0]++;
            if (show[0]) {
                int er = comm_emit(&outb, A.line.data ? A.line.data : "", A.line.len, 0, outdelim, zero);
                if (er != 0) { status = er < 0 ? 141 : 130; break; }
            }
            ha = comm_stream_read(&A, zero, check_active, abort_disorder, &order_bad);
            if (ha < 0) { status = 1; abort_now = (ha == -2); break; }
        } else if (cmp > 0) {
            counts[1]++;
            if (show[1]) {
                int er = comm_emit(&outb, B.line.data ? B.line.data : "", B.line.len, pad2, outdelim, zero);
                if (er != 0) { status = er < 0 ? 141 : 130; break; }
            }
            hb = comm_stream_read(&B, zero, check_active, abort_disorder, &order_bad);
            if (hb < 0) { status = 1; abort_now = (hb == -2); break; }
        } else {
            counts[2]++;
            if (show[2]) {
                int er = comm_emit(&outb, A.line.data ? A.line.data : "", A.line.len, pad3, outdelim, zero);
                if (er != 0) { status = er < 0 ? 141 : 130; break; }
            }
            ha = comm_stream_read(&A, zero, check_active, abort_disorder, &order_bad);
            if (ha < 0) { status = 1; abort_now = (ha == -2); break; }
            hb = comm_stream_read(&B, zero, check_active, abort_disorder, &order_bad);
            if (hb < 0) { status = 1; abort_now = (hb == -2); break; }
        }
        if (ws_cancel_requested()) { status = status ? status : 130; break; }
    }
    if (!abort_now && order_bad && status == 0) {
        errf("comm: input is not in sorted order\n");
        status = 1;
    }
    if (!abort_now && total && (status == 0 || status == 1)) {
        sb_reset(&outb);
        for (int k = 0; k < 3; k++) {
            sb_printf(&outb, "%zu", counts[k]);
            sb_adds(&outb, outdelim);
        }
        sb_adds(&outb, "total");
        sb_addc(&outb, zero ? '\0' : '\n');
        io_write(ws_io, 0, outb.data ? outb.data : "", outb.len);
        io_flush(ws_io);
        if (ws_pipe_broken()) status = status ? status : 141;
    }
comm_done:
    sb_free(&outb);
    comm_stream_free(&A);
    comm_stream_free(&B);
    return status;
}
/* -------------------------------------------------------------------- fmt */

/* GNU fmt 不是贪心填行：它在一段文字上做代价最优的断行，同时惩罚行偏离 goal、
   相邻行长度差（raggedness）、过多行数、句中断行与孤行/寡行。这里按 GNU fmt.c
   的代价模型实现同样的动态规划（见 coreutils src/fmt.c 的 fmt_paragraph/line_cost/
   base_cost），输入按单个空格分隔时与 GNU 逐字节一致。 */
typedef struct {
    const char *text;
    int len;
    int space; /* 此词后面的空格数 */
    unsigned paren : 1; /* 以开括号/引号开头 */
    unsigned period : 1; /* 以 [.?!][])"']* 结尾 */
    unsigned punct : 1; /* 以标点结尾 */
    unsigned final : 1; /* 句尾 */
} fmtword;

typedef struct {
    char **items;
    int *spaces;
    unsigned char *finals;
    size_t count, cap;
} fmtpara;

static void fp_init(fmtpara *p) { memset(p, 0, sizeof(*p)); }

static void fp_push(fmtpara *p, char *word, int space, unsigned char final) {
    if (p->count == p->cap) {
        p->cap = p->cap ? p->cap * 2 : 16;
        p->items = (char **)xrealloc(p->items, p->cap * sizeof(char *));
        p->spaces = (int *)xrealloc(p->spaces, p->cap * sizeof(int));
        p->finals = (unsigned char *)xrealloc(p->finals, p->cap * sizeof(unsigned char));
    }
    p->items[p->count] = word;
    p->spaces[p->count] = space;
    p->finals[p->count] = final;
    p->count++;
}

static void fp_clear(fmtpara *p) {
    for (size_t i = 0; i < p->count; i++) xfree(p->items[i]);
    p->count = 0;
}

static void fp_free(fmtpara *p) {
    fp_clear(p);
    xfree(p->items);
    xfree(p->spaces);
    xfree(p->finals);
    memset(p, 0, sizeof(*p));
}

static int fmt_word_period(const char *s, int len) {
    int last = len > 0 ? len - 1 : 0;
    while (last > 0 && strchr(")]'\"", s[last]) != NULL) last--;
    return len > 0 && strchr(".?!", s[last]) != NULL;
}

/* 按行收集单词，保留词间空格数，并按 GNU 规则判定句尾（word->final）：
   句尾 = 以 .?! 结尾且位于原行末或后面至少两个空格；原行末的空格数归一为 1 或 2。 */
static void fmt_collect_line(const char *line, size_t ll, size_t indent, fmtpara *para) {
    size_t k = indent;
    while (k < ll) {
        while (k < ll && (line[k] == ' ' || line[k] == '\t' || line[k] == '\r')) k++;
        if (k >= ll) break;
        size_t j = k;
        while (j < ll && line[j] != ' ' && line[j] != '\t' && line[j] != '\r') j++;
        char *word = xstrndup(line + k, j - k);
        int period = fmt_word_period(word, (int)(j - k));
        size_t s = j;
        while (s < ll && (line[s] == ' ' || line[s] == '\t' || line[s] == '\r')) s++;
        int at_line_end = (s >= ll);
        int raw = (int)(s - j);
        int final = period && (at_line_end || raw > 1);
        int space = at_line_end ? (final ? 2 : 1) : (raw > 0 ? raw : 1);
        fp_push(para, word, space, (unsigned char)final);
        k = s;
    }
}

static long long fmt_sq(long long n) { return n * n; }
static long long fmt_short_cost(long long n) { return fmt_sq(n * 10); }
static long long fmt_line_cost(const fmtword *w, const size_t *nxt, const size_t *line_len,
                               size_t next, size_t n, int len, int goal) {
    if (next == n) return 0; /* 最后一行不计长度代价 */
    long long cost = fmt_short_cost((long long)goal - len);
    if (nxt[next] != n) cost += fmt_short_cost((long long)len - line_len[next]) / 2;
    (void)w;
    return cost;
}

static long long fmt_base_cost(const fmtword *w, size_t i) {
    const long long line_cost = 4900; /* EQUIV(70) */
    const long long sentence_bonus = 2500; /* EQUIV(50) */
    const long long nobreak_cost = 360000; /* EQUIV(600) */
    const long long punct_bonus = 1600; /* EQUIV(40) */
    long long cost = line_cost;
    if (i > 0) {
        const fmtword *prev = &w[i - 1];
        if (prev->period) {
            if (prev->final) cost -= sentence_bonus;
            else cost += nobreak_cost;
        } else if (prev->punct) {
            cost -= punct_bonus;
        } else if (i > 1 && w[i - 2].final) {
            cost += 40000 / (prev->len + 2); /* WIDOW_COST */
        }
    }
    if (w[i].paren) cost -= punct_bonus; /* PAREN_BONUS */
    else if (w[i].final) cost += 22500 / (w[i].len + 2); /* ORPHAN_COST */
    return cost;
}

static void fmt_emit_line(fmtpara *para, size_t from, size_t to, const char *prefix) {
    out(prefix ? prefix : "");
    for (size_t k = from; k < to; k++) {
        if (k > from) {
            int sp = para->spaces[k - 1];
            if (sp < 1) sp = 1;
            while (sp-- > 0) out(" ");
        }
        out(para->items[k]);
    }
    out("\n");
}

static void fmt_paragraph(fmtpara *para, int width, int goal, const char *prefix) {
    size_t n = para->count;
    if (!n) return;
    const char *pfx = prefix ? prefix : "";
    size_t plen = strlen(pfx);
    fmtword *w = (fmtword *)xcalloc(n, sizeof(fmtword));
    for (size_t i = 0; i < n; i++) {
        const char *s = para->items[i];
        int len = (int)strlen(s);
        w[i].text = s;
        w[i].len = len;
        w[i].space = para->spaces[i];
        w[i].paren = (len > 0 && strchr("(['`\"", s[0]) != NULL);
        int last = len > 0 ? len - 1 : 0;
        w[i].punct = len > 0 && ispunct((unsigned char)s[last]);
        while (last > 0 && strchr(")]'\"", s[last]) != NULL) last--;
        w[i].period = len > 0 && strchr(".?!", s[last]) != NULL;
        w[i].final = para->finals[i] ? 1 : 0;
    }
    /* GNU 在读完段落后强制把最后一个词标成句尾 */
    w[n - 1].period = 1;
    w[n - 1].final = 1;

    long long *best = (long long *)xmalloc(sizeof(long long) * (n + 1));
    size_t *nxt = (size_t *)xmalloc(sizeof(size_t) * (n + 1));
    size_t *line_len = (size_t *)xmalloc(sizeof(size_t) * (n + 1));
    best[n] = 0;
    nxt[n] = n;
    line_len[n] = 0;
    for (size_t i = n; i-- > 0;) {
        long long bestcost = LLONG_MAX;
        int len = (int)plen + w[i].len;
        size_t br = i;
        for (;;) {
            br++;
            long long wcost = fmt_line_cost(w, nxt, line_len, br, n, len, goal) + best[br];
            if (wcost < bestcost) {
                bestcost = wcost;
                nxt[i] = br;
                line_len[i] = (size_t)len;
            }
            if (br == n) break;
            len += w[br - 1].space + w[br].len; /* 达到/超过宽度则不再考虑更长的行 */
            if (len >= width) break;
        }
        best[i] = bestcost + fmt_base_cost(w, i);
    }
    for (size_t i = 0; i < n; i = nxt[i]) fmt_emit_line(para, i, nxt[i], pfx);
    xfree(w);
    xfree(best);
    xfree(nxt);
    xfree(line_len);
}

static void fmt_split_line(const char *line, size_t ll, int width, int goal, int split_only) {
    size_t indent = 0;
    while (indent < ll && (line[indent] == ' ' || line[indent] == '\t')) indent++;
    int blank = 1;
    for (size_t k = indent; k < ll; k++)
        if (line[k] != ' ' && line[k] != '\t' && line[k] != '\r') { blank = 0; break; }
    (void)split_only;
    if (blank) return;
    /* prefix 用堆上的小串，避免指向输入数据的临时区 */
    char *prefix = xstrndup(line, indent);
    fmtpara para;
    fp_init(&para);
    fmt_collect_line(line, ll, indent, &para);
    if (para.count) fmt_paragraph(&para, width, goal, prefix);
    fp_free(&para);
    xfree(prefix);
}

/* 按原行处理：-s 只折长行不合并；普通模式把连续非空行并成段落并沿用首行缩进 */
static void fmt_text(const char *data, size_t len, int width, int goal, int split_only) {
    if (split_only) {
        const char *p = data, *end = data + len;
        while (p < end) {
            const char *nl = memchr(p, '\n', (size_t)(end - p));
            size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
            size_t indent = 0;
            while (indent < ll && (p[indent] == ' ' || p[indent] == '\t' || p[indent] == '\r')) indent++;
            if (indent == ll) out("\n");
            else fmt_split_line(p, ll, width, goal, 1);
            if (!nl) {
                out("\n");
                break;
            }
            p = nl + 1;
            if (p == end) break;
        }
        return;
    }
    fmtpara para;
    fp_init(&para);
    char *prefix = NULL;
    size_t para_indent = 0;
    const char *p = data, *end = data + len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
        size_t indent = 0;
        while (indent < ll && (p[indent] == ' ' || p[indent] == '\t' || p[indent] == '\r')) indent++;
        if (indent == ll) {
            if (para.count) {
                fmt_paragraph(&para, width, goal, prefix ? prefix : "");
                fp_clear(&para);
            }
            if (prefix) { xfree(prefix); prefix = NULL; }
            para_indent = 0;
            out("\n");
        } else {
            /* GNU 普通模式下缩进不同的行属于新段落，不能并进当前段落 */
            if (para.count && indent != para_indent) {
                fmt_paragraph(&para, width, goal, prefix ? prefix : "");
                fp_clear(&para);
                xfree(prefix);
                prefix = NULL;
            }
            if (!prefix) {
                prefix = xstrndup(p, indent);
                para_indent = indent;
            }
            fmt_collect_line(p, ll, indent, &para);
        }
        if (!nl) break;
        p = nl + 1;
    }
    if (para.count) fmt_paragraph(&para, width, goal, prefix ? prefix : "");
    if (prefix) xfree(prefix);
    fp_free(&para);
}

/* fmt — 重新断行。
 * 用法：fmt [-w 宽度] [文件...]
 * 要点：按 GNU 同款代价最优算法断行（行宽偏差、相邻行差、标点与孤寡行）。
 */
int applet_fmt(int argc, char **argv) {
    int width = 75, goal = 0, split_only = 0, width_set = 0, i = 1;
    for (; i < argc; i++) {
        if (strncmp(argv[i], "-g", 2) == 0) {
            const char *v = argv[i][2] ? argv[i] + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("fmt: option requires an argument -- 'g'\n");
                return 2;
            }
            goal = atoi(v);
            if (goal <= 0) {
                errf("fmt: invalid width: '%s'\n", v);
                return 2;
            }
            continue;
        }
        if (strcmp(argv[i], "-s") == 0) {
            split_only = 1;
            continue;
        }
        if (strcmp(argv[i], "-u") == 0 || strcmp(argv[i], "-c") == 0) continue;
        if (strncmp(argv[i], "-w", 2) == 0) {
            const char *v = argv[i][2] ? argv[i] + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("fmt: option requires an argument -- 'w'\n");
                return 2;
            }
            width = atoi(v);
            if (width <= 0) {
                errf("fmt: invalid width: '%s'\n", v);
                return 2;
            }
            width_set = 1;
            continue;
        }
        if (argv[i][0] != '-' || !argv[i][1]) break;
        errf("fmt: invalid option -- '%c'\n", argv[i][1]);
        return 2;
    }
    /* GNU：只给 -g 时宽度取 goal+10；默认 goal 是宽度的 93.5%（187/200） */
    if (goal > 0 && !width_set) width = goal + 10;
    if (goal <= 0) goal = width * 187 / 200;
    if (goal > width) {
        errf("fmt: invalid goal: '%d'\n", goal);
        return 2;
    }
    if (i >= argc) {
        strbuf in;
        sb_init(&in);
        if (read_stdin_all(&in) < 0) {
            sb_free(&in);
            return 1;
        }
        fmt_text(in.data ? in.data : "", in.len, width, goal, split_only);
        sb_free(&in);
        return 0;
    }
    int rc = 0;
    for (; i < argc; i++) {
        size_t len = 0;
        char *data = read_file_all("fmt", argv[i], &len);
        if (!data) {
            rc = 1;
            continue;
        }
        fmt_text(data, len, width, goal, split_only);
        xfree(data);
    }
    return rc;
}

/* ----------------------------------------------------------------- column */

/* CJK and fullwidth forms occupy two terminal cells */
static size_t disp_width(const char *s) {
    size_t w = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p;) {
        unsigned cp = *p;
        int extra = 0;
        if (cp < 0x80) {
            /* the shared p++ below advances it */
        } else if ((cp & 0xE0) == 0xC0) {
            extra = 1;
            cp &= 0x1F;
        } else if ((cp & 0xF0) == 0xE0) {
            extra = 2;
            cp &= 0x0F;
        } else {
            extra = 3;
            cp &= 0x07;
        }
        for (int k = 0; k < extra && p[1]; k++) cp = (cp << 6) | (*(++p) & 0x3F);
        p++;
        int wide = (cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0xA4CF) ||
                   (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
                   (cp >= 0xFE30 && cp <= 0xFE6F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
                   (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x20000 && cp <= 0x3FFFD);
        w += wide ? 2 : 1;
    }
    return w;
}

static void column_split(const char *line, const char *sep, strvec *cells) {
    if (!sep || !*sep) {
        const char *p = line;
        while (*p) {
            while (*p == ' ' || *p == '\t') p++;
            if (!*p) break;
            const char *start = p;
            while (*p && *p != ' ' && *p != '\t') p++;
            sv_push_own(cells, xstrndup(start, (size_t)(p - start)));
        }
        return;
    }
    const char *start = line;
    for (const char *p = line;; p++) {
        if (*p == 0) {
            sv_push_own(cells, xstrdup(start));
            break;
        }
        if (strchr(sep, *p)) {
            sv_push_own(cells, xstrndup(start, (size_t)(p - start)));
            start = p + 1;
        }
    }
}

static int column_load(const char *path, strbuf *in) {
    size_t len = 0;
    char *data = read_file_all("column", path, &len);
    if (!data) return -1;
    sb_add(in, data, len);
    xfree(data);
    return 0;
}

/* column — 按列对齐输出。
 * 用法：column [-t] [-s 分隔符]
 * 要点：需要先读完输入才能算列宽，内存占用与输入成正比。
 */
int applet_column(int argc, char **argv) {
    int table = 0, i = 1;
    const char *sep = NULL, *outsep = "  ";
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-t") == 0) {
            table = 1;
            continue;
        }
        if ((argv[i][1] == 's' || argv[i][1] == 'o' || argv[i][1] == 'c') &&
            (argv[i][2] || i + 1 < argc)) {
            char opt = argv[i][1];
            const char *v = argv[i][2] ? argv[i] + 2 : argv[++i];
            if (opt == 's') sep = v;
            else if (opt == 'o') outsep = v;
            else {
                errf("column: -c is not supported\n");
                return 2;
            }
            continue;
        }
        if (argv[i][0] == '-' && argv[i][1]) {
            errf("column: invalid option -- '%c'\n", argv[i][1]);
            return 2;
        }
        break;
    }
    strbuf in;
    sb_init(&in);
    if (i >= argc) {
        if (read_stdin_all(&in) < 0) {
            sb_free(&in);
            return 1;
        }
    } else {
        for (int k = i; k < argc; k++) {
            if (column_load(argv[k], &in) < 0) {
                sb_free(&in);
                return 1;
            }
        }
    }
    strvec lines;
    sv_init(&lines);
    split_lines(in.data ? in.data : "", in.len, &lines);
    sb_free(&in);

    if (!table) {
        for (size_t k = 0; k < lines.count; k++) {
            out(lines.items[k]);
            out("\n");
        }
        sv_free(&lines);
        return 0;
    }

    /* GNU column -t ignores blank input lines entirely and pads every non-blank
       row out to the table's full column count; the final column is never
       right-padded, so a missing trailing field only leaves the preceding
       separator visible. */
    size_t nrows = 0, ncols = 0;
    for (size_t r = 0; r < lines.count; r++)
        if (lines.items[r][0]) nrows++;
    strvec *rows = (strvec *)xcalloc(nrows ? nrows : 1, sizeof(strvec));
    size_t ri = 0;
    for (size_t r = 0; r < lines.count; r++) {
        if (!lines.items[r][0]) continue;
        sv_init(&rows[ri]);
        column_split(lines.items[r], sep, &rows[ri]);
        if (rows[ri].count > ncols) ncols = rows[ri].count;
        ri++;
    }
    size_t *w = (size_t *)xcalloc(ncols ? ncols : 1, sizeof(size_t));
    for (size_t r = 0; r < nrows; r++)
        for (size_t c = 0; c < rows[r].count; c++) {
            size_t dw = disp_width(rows[r].items[c]);

            if (dw > w[c]) w[c] = dw;
        }

    for (size_t r = 0; r < nrows; r++) {
        for (size_t c = 0; c < ncols; c++) {
            const char *cell = (c < rows[r].count) ? rows[r].items[c] : "";
            size_t dw = disp_width(cell);
            out(cell);
            if (c + 1 < ncols) {
                for (size_t k = dw; k < w[c]; k++) out(" ");
                out(outsep);
            }
        }
        out("\n");
    }
    for (size_t r = 0; r < nrows; r++) sv_free(&rows[r]);
    xfree(rows);
    xfree(w);
    sv_free(&lines);
    return 0;
}

/* ---------------------------------------------------------------- hexdump */

static void hexdump_canonical(const unsigned char *p, size_t n, unsigned long long off) {
    outf("%08llx  ", off);
    for (size_t i = 0; i < 16; i++) {
        if (i == 8) out(" ");
        if (i < n) outf("%02x ", p[i]);
        else out("   ");
    }
    out(" |");
    for (size_t i = 0; i < n; i++) {
        char c = (p[i] >= 0x20 && p[i] < 0x7f) ? (char)p[i] : '.';
        outn(&c, 1);
    }
    out("|\n");
}

static void hexdump_line(const unsigned char *p, size_t n, unsigned long long off, char style) {
    if (style == 'C') {
        hexdump_canonical(p, n, off);
        return;
    }
    outf("%07llx", off);
    if (style == 'c') {
        for (size_t i = 0; i < n; i++) {
            unsigned char c = p[i];
            if (c >= 0x20 && c < 0x7f) outf("   %c", c);
            else if (c == '\n') out("  \\n");
            else if (c == '\t') out("  \\t");
            else outf(" %03o", c);
        }
    } else if (style == 'b') {
        for (size_t i = 0; i < n; i++) outf(" %03o", p[i]);
    } else {
        /* default / -x: 16-bit little-endian words, like GNU hexdump */
        for (size_t i = 0; i < n; i += 2) {
            unsigned v = p[i];
            if (i + 1 < n) v |= (unsigned)p[i + 1] << 8;
            outf(" %04x", v);
        }
    }
    out("\n");
}

/* hexdump — 十六进制转储。
 * 用法：hexdump [-C] [文件...]
 * 要点：默认两字节一组，-C 为规范格式。
 */
int applet_hexdump(int argc, char **argv) {
    char style = 'x';
    long long skip = 0, limit = -1;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-C") == 0) {
            style = 'C';
            continue;
        }
        if (strcmp(a, "-b") == 0) {
            style = 'b';
            continue;
        }
        if (strcmp(a, "-c") == 0) {
            style = 'c';
            continue;
        }
        if (strcmp(a, "-x") == 0 || strcmp(a, "-d") == 0 || strcmp(a, "-o") == 0) {
            style = 'x';
            continue;
        }
        if (strcmp(a, "-n") == 0 && i + 1 < argc) {
            limit = atoll(argv[++i]);
            continue;
        }
        if (strcmp(a, "-s") == 0 && i + 1 < argc) {
            skip = atoll(argv[++i]);
            continue;
        }
        if (a[0] == '-' && a[1]) {
            errf("hexdump: invalid option -- '%c'\n", a[1]);
            return 2;
        }
        break;
    }
    strbuf in;
    sb_init(&in);
    if (i >= argc) {
        if (read_stdin_all(&in) < 0) {
            sb_free(&in);
            return 1;
        }
    } else {
        size_t len = 0;
        char *data = read_file_all("hexdump", argv[i], &len);
        if (!data) {
            sb_free(&in);
            return 1;
        }
        sb_add(&in, data, len);
        xfree(data);
    }
    const unsigned char *buf = (const unsigned char *)(in.data ? in.data : "");
    size_t len = in.len;
    if (skip > 0) {
        if ((size_t)skip >= len) len = 0;
        else {
            len -= (size_t)skip;
            buf += skip;
        }
        if (len == 0) skip = 0;
    }
    if (limit >= 0 && (size_t)limit < len) len = (size_t)limit;
    for (size_t off = 0; off < len; off += 16) {
        size_t n = len - off < 16 ? len - off : 16;
        hexdump_line(buf + off, n, (unsigned long long)skip + off, style);
    }
    outf("%07llx\n", (unsigned long long)skip + (unsigned long long)len);
    sb_free(&in);
    return 0;
}
