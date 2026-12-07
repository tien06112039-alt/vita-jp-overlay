#include "translate.h"

#include <string.h>

#include "json.h"
#include "utf.h"

char *vjo_tr_build_request(VjoArena *a, const char *text)
{
    static const char hex[] = "0123456789ABCDEF";
    VjoBuf b;
    vjo_buf_init(&b, a);
    vjo_buf_puts(&b, "q=");
    for (; *text; text++) {
        unsigned char c = (unsigned char)*text;
        if (c == '\r')
            continue;
        if (c == '\n')
            c = ' ';
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            vjo_buf_putc(&b, (char)c);
        } else {
            vjo_buf_putc(&b, '%');
            vjo_buf_putc(&b, hex[c >> 4]);
            vjo_buf_putc(&b, hex[c & 15]);
        }
    }
    return b.oom ? NULL : vjo_buf_cstr(&b);
}

char *vjo_tr_parse_response(VjoArena *a, const char *json, size_t len)
{
    VjoJson j;
    VjoBuf out;
    const char **parts;
    int list, n, i;

    if (vjo_json_parse(a, json, len, &j) < 0)
        return NULL;
    list = vjo_json_arr_get(&j, 0, 0);
    if (list < 0 || !vjo_json_is_type(&j, list, JSMN_ARRAY) || j.t[list].size <= 0)
        return NULL;
    n = j.t[list].size;
    parts = (const char **)vjo_arena_zalloc(a, sizeof(*parts) * (size_t)n);
    if (!parts)
        return NULL;
    i = list + 1;
    for (int k = 0; k < n; k++, i = vjo_json_skip(&j, i)) {
        int s = vjo_json_arr_get(&j, i, 0);
        if (s >= 0 && vjo_json_is_type(&j, s, JSMN_STRING) && !(parts[k] = vjo_json_str(a, &j, s)))
            return NULL;
    }
    vjo_buf_init(&out, a);
    for (int k = 0; k < n; k++)
        if (parts[k])
            vjo_buf_puts(&out, parts[k]);
    return out.oom || !out.len ? NULL : vjo_buf_cstr(&out);
}

static const struct {
    char base;
    const char *letters;
} accents[] = {
    {'a', "àáảãạăằắẳẵặâầấẩẫậ"}, {'A', "ÀÁẢÃẠĂẰẮẲẴẶÂẦẤẨẪẬ"},
    {'e', "èéẻẽẹêềếểễệ"},       {'E', "ÈÉẺẼẸÊỀẾỂỄỆ"},
    {'i', "ìíỉĩị"},             {'I', "ÌÍỈĨỊ"},
    {'o', "òóỏõọôồốổỗộơờớởỡợ"}, {'O', "ÒÓỎÕỌÔỒỐỔỖỘƠỜỚỞỠỢ"},
    {'u', "ùúủũụưừứửữự"},       {'U', "ÙÚỦŨỤƯỪỨỬỮỰ"},
    {'y', "ỳýỷỹỵ"},             {'Y', "ỲÝỶỸỴ"},
    {'d', "đ"},                 {'D', "Đ"},
};

static char base_letter(uint32_t cp)
{
    for (size_t k = 0; k < sizeof(accents) / sizeof(accents[0]); k++) {
        const char *s = accents[k].letters;
        size_t len = strlen(s), i = 0;
        while (i < len)
            if (vjo_utf8_next(s, len, &i) == cp)
                return accents[k].base;
    }
    return 0;
}

void vjo_tr_remove_accents(char *s)
{
    size_t len = strlen(s), i = 0, o = 0;
    while (i < len) {
        size_t start = i;
        uint32_t cp = vjo_utf8_next(s, len, &i);
        char c;
        if (cp >= 0x300 && cp <= 0x36F) /* combining marks */
            continue;
        c = cp >= 0x80 ? base_letter(cp) : 0;
        if (c) {
            s[o++] = c;
        } else {
            memmove(s + o, s + start, i - start);
            o += i - start;
        }
    }
    s[o] = '\0';
}

/* ---- pronouns ---- */

static int is_letter(uint32_t cp)
{
    return (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || (cp >= 0xC0 && cp < 0x2000);
}

/* The word after (dir 1) or before (dir -1) the one at [s, e), across spaces
 * only: whether it is `word`. */
static int neighbour_is(const char *t, size_t len, size_t s, size_t e, int dir, const char *word)
{
    size_t n = strlen(word);
    if (dir > 0) {
        size_t i = e;
        while (i < len && t[i] == ' ')
            i++;
        if (i == e || i + n > len || memcmp(t + i, word, n))
            return 0;
        i += n;
        return i >= len || !is_letter(vjo_utf8_next(t, len, &i));
    } else {
        size_t i = s;
        while (i > 0 && t[i - 1] == ' ')
            i--;
        if (i == s || i < n || memcmp(t + i - n, word, n))
            return 0;
        i -= n;
        return !i || t[i - 1] == ' ' || (unsigned char)t[i - 1] < 'A';
    }
}

static int one_of(const char *t, size_t s, size_t n, const char *a, const char *b, const char *c)
{
    const char *w[3] = {a, b, c};
    for (int k = 0; k < 3; k++)
        if (strlen(w[k]) == n && !memcmp(t + s, w[k], n))
            return k + 1;
    return 0;
}

char *vjo_tr_pronouns(VjoArena *a, char *text, int style)
{
    /* by style: {lower, Capitalized, UPPER} */
    static const char *const me[][3] = {{"ta", "Ta", "TA"}, {"tao", "Tao", "TAO"}};
    static const char *const you[][3] = {{"ngươi", "Ngươi", "NGƯƠI"}, {"mày", "Mày", "MÀY"}};
    static const char *const friend_after[] = {"bè", "gái", "trai", "thân", "đời", "đồng", "học", "cùng", "hữu"};
    static const char *const friend_before[] = {"người", "Người", "kết", "tình", "làm"};
    size_t len, i = 0, copied = 0;
    VjoBuf out;
    if (!text || (style != VJO_PRONOUNS_TA_NGUOI && style != VJO_PRONOUNS_TAO_MAY))
        return text;
    len = strlen(text);
    vjo_buf_init(&out, a);
    while (i < len) {
        size_t s = i, e;
        const char *repl = NULL;
        int k;
        if (!is_letter(vjo_utf8_next(text, len, &i)))
            continue;
        e = i;
        while (i < len) {
            size_t next = i;
            if (!is_letter(vjo_utf8_next(text, len, &next)))
                break;
            e = i = next;
        }
        if ((k = one_of(text, s, e - s, "tôi", "Tôi", "TÔI")) != 0) {
            if (!neighbour_is(text, len, s, e, 1, "luyện"))
                repl = me[style - 1][k - 1];
        } else if ((k = one_of(text, s, e - s, "bạn", "Bạn", "BẠN")) != 0) {
            int keep = 0;
            for (size_t n = 0; n < sizeof(friend_after) / sizeof(friend_after[0]); n++)
                keep |= neighbour_is(text, len, s, e, 1, friend_after[n]);
            for (size_t n = 0; n < sizeof(friend_before) / sizeof(friend_before[0]); n++)
                keep |= neighbour_is(text, len, s, e, -1, friend_before[n]);
            if (!keep)
                repl = you[style - 1][k - 1];
        }
        if (repl) {
            vjo_buf_append(&out, text + copied, s - copied);
            vjo_buf_puts(&out, repl);
            copied = e;
        }
    }
    if (!copied)
        return text;
    vjo_buf_append(&out, text + copied, len - copied);
    return out.oom ? text : vjo_buf_cstr(&out);
}

/* ---- replace.txt: the user's own replacements ---- */

static uint32_t cp_upper(uint32_t cp)
{
    if (cp >= 'a' && cp <= 'z')
        return cp - 32;
    if (cp >= 0xE0 && cp <= 0xFE && cp != 0xF7) /* à á â ã è é ê ì í ò ó ô õ ù ú ý */
        return cp - 32;
    if (cp == 0x103 || cp == 0x111 || cp == 0x129 || cp == 0x169 || cp == 0x1A1 || cp == 0x1B0) /* ă đ ĩ ũ ơ ư */
        return cp - 1;
    if (cp >= 0x1EA0 && cp <= 0x1EF9 && (cp & 1)) /* ạ ả ấ ầ ... ỹ */
        return cp - 1;
    return cp;
}

/* s with its first letter (all 0) or every letter (all 1) in capitals, into
 * out; its length, or 0 if it does not fit. */
static size_t capitals(const char *s, size_t n, int all, char *out, size_t cap)
{
    size_t i = 0, o = 0;
    int first = 1;
    while (i < n) {
        uint32_t cp = vjo_utf8_next(s, n, &i);
        char tmp[4];
        int k;
        if (all || first)
            cp = cp_upper(cp);
        first = 0;
        k = vjo_utf8_encode(cp, tmp);
        if (k <= 0 || o + (size_t)k >= cap)
            return 0;
        memcpy(out + o, tmp, (size_t)k);
        o += (size_t)k;
    }
    out[o] = '\0';
    return o;
}

#define MAX_RULES 64
#define MAX_FROM 63
#define MAX_TO 127

typedef struct {
    char *from, *to;
    size_t fl, tl;
    int first_letter, last_letter; /* the phrase starts / ends with a letter: it must be a whole word */
} RuleForm;

typedef struct {
    RuleForm f[3]; /* as written, Capitalized, UPPER */
} Rule;

static int make_form(VjoArena *a, RuleForm *f, const char *from, size_t fl, const char *to, size_t tl, int mode)
{
    char fb[MAX_FROM + 1], tb[MAX_TO + 1];
    size_t i = 0;
    uint32_t cp = 0;
    if (mode == 0) {
        memcpy(fb, from, fl);
        fb[fl] = '\0';
        memcpy(tb, to, tl);
        tb[tl] = '\0';
    } else {
        fl = capitals(from, fl, mode == 2, fb, sizeof(fb));
        if (!fl)
            return -1;
        if (tl) {
            tl = capitals(to, tl, mode == 2, tb, sizeof(tb));
            if (!tl)
                return -1;
        } else {
            tb[0] = '\0';
        }
    }
    f->from = (char *)vjo_arena_alloc(a, fl + 1);
    f->to = (char *)vjo_arena_alloc(a, tl + 1);
    if (!f->from || !f->to)
        return -1;
    memcpy(f->from, fb, fl + 1);
    memcpy(f->to, tb, tl + 1);
    f->fl = fl;
    f->tl = tl;
    f->first_letter = is_letter(vjo_utf8_next(fb, fl, &i));
    i = 0;
    while (i < fl)
        cp = vjo_utf8_next(fb, fl, &i);
    f->last_letter = is_letter(cp);
    return 0;
}

static int is_blank_char(char c)
{
    return c == ' ' || c == '\t' || c == '\r';
}

/* Lines "from = to" (or "from -> to"); ; or # starts a comment line. */
static int parse_rules(VjoArena *a, const char *rules, Rule *out, int max)
{
    int n = 0;
    const char *line = rules;
    while (*line && n < max) {
        const char *e = strchr(line, '\n'), *next, *s, *sep = NULL, *fe, *ts, *te;
        size_t seplen = 0;
        if (!e)
            e = line + strlen(line);
        next = *e ? e + 1 : e;
        s = line;
        line = next;
        while (s < e && is_blank_char(*s))
            s++;
        if (s >= e || *s == ';' || *s == '#')
            continue;
        for (const char *p = s; p < e; p++) {
            if (*p == '=') {
                sep = p;
                seplen = (p + 1 < e && p[1] == '>') ? 2 : 1;
                break;
            }
            if (*p == '-' && p + 1 < e && p[1] == '>') {
                sep = p;
                seplen = 2;
                break;
            }
        }
        if (!sep)
            continue;
        fe = sep;
        while (fe > s && is_blank_char(fe[-1]))
            fe--;
        ts = sep + seplen;
        te = e;
        while (ts < te && is_blank_char(*ts))
            ts++;
        while (te > ts && is_blank_char(te[-1]))
            te--;
        if (fe == s || (size_t)(fe - s) > MAX_FROM || (size_t)(te - ts) > MAX_TO)
            continue;
        memset(&out[n], 0, sizeof(out[n]));
        for (int m = 0; m < 3; m++)
            if (make_form(a, &out[n].f[m], s, (size_t)(fe - s), ts, (size_t)(te - ts), m) < 0)
                out[n].f[m].fl = 0; /* this form is left out */
        if (out[n].f[0].fl)
            n++;
    }
    return n;
}

char *vjo_tr_replace(VjoArena *a, char *text, const char *rules)
{
    Rule *r;
    int n;
    size_t len, i = 0, copied = 0;
    int prev_letter = 0;
    VjoBuf out;
    if (!text || !rules || !*rules)
        return text;
    r = (Rule *)vjo_arena_alloc(a, MAX_RULES * sizeof(Rule));
    if (!r)
        return text;
    n = parse_rules(a, rules, r, MAX_RULES);
    if (n <= 0)
        return text;
    len = strlen(text);
    vjo_buf_init(&out, a);
    while (i < len) {
        const RuleForm *best = NULL;
        size_t s = i, step = i;
        uint32_t cp;
        for (int k = 0; k < n; k++) {
            for (int m = 0; m < 3; m++) {
                const RuleForm *f = &r[k].f[m];
                if (!f->fl || f->fl > len - i || (best && f->fl <= best->fl) || memcmp(text + i, f->from, f->fl))
                    continue;
                if (f->first_letter && prev_letter)
                    continue;
                if (f->last_letter && i + f->fl < len) {
                    size_t j = i + f->fl;
                    if (is_letter(vjo_utf8_next(text, len, &j)))
                        continue;
                }
                best = f;
            }
        }
        if (best) {
            vjo_buf_append(&out, text + copied, s - copied);
            vjo_buf_append(&out, best->to, best->tl);
            i += best->fl;
            copied = i;
            prev_letter = best->last_letter;
            continue;
        }
        cp = vjo_utf8_next(text, len, &step);
        prev_letter = is_letter(cp);
        i = step;
    }
    if (!copied)
        return text;
    vjo_buf_append(&out, text + copied, len - copied);
    return out.oom ? text : vjo_buf_cstr(&out);
}
