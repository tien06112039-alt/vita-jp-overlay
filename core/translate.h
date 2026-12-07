/* English -> Vietnamese with Google Translate's keyless endpoint
 * (unofficial: it may be rate limited or change). */
#ifndef VJO_TRANSLATE_H
#define VJO_TRANSLATE_H

#include <stddef.h>

#include "arena.h"

#define VJO_TR_HOST "translate.googleapis.com"
#define VJO_TR_PATH "/translate_a/single?client=gtx&sl=en&tl=vi&dt=t"

/* "q=<percent-encoded text>"; line breaks become spaces. NULL on OOM. */
char *vjo_tr_build_request(VjoArena *a, const char *text);
/* The translated segments of [[["vi","en",...],...],...], joined.
 * Returns NULL on an unexpected response or OOM. */
char *vjo_tr_parse_response(VjoArena *a, const char *json, size_t len);
/* Replaces Vietnamese letters with their ASCII base letters, in place. */
void vjo_tr_remove_accents(char *s);

/* Pronoun styles for the Vietnamese: "tôi" / "bạn" become another pair. */
enum { VJO_PRONOUNS_OFF = 0, VJO_PRONOUNS_TA_NGUOI = 1, VJO_PRONOUNS_TAO_MAY = 2 };

/* text with the pronouns of the style, in the arena; text itself when off or
 * out of memory. "bạn" meaning friend (bạn bè, người bạn...) is kept. */
char *vjo_tr_pronouns(VjoArena *a, char *text, int style);

/* replace.txt: lines "from = to" (or "from -> to"; ; or # starts a comment).
 * Whole words or phrases, in this form, Capitalized and UPPER; the longest
 * one wins; an empty "to" deletes the word. text itself if there are no
 * rules, nothing to replace or out of memory. */
char *vjo_tr_replace(VjoArena *a, char *text, const char *rules);

#endif
