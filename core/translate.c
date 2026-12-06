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
