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

#endif
