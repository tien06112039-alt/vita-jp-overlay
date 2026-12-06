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
