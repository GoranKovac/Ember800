/* SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ilya Kuznetsov · Rooftop Studio */
/* Tiny JSON reader (tokenizer, jsmn-style) and a string builder for
 * writing. Enough for ff800d's own messages; not a general library. */
#ifndef FF800_JSON_H
#define FF800_JSON_H

#include <stdbool.h>
#include <stddef.h>

enum json_type { JSON_NONE, JSON_OBJECT, JSON_ARRAY, JSON_STRING, JSON_PRIMITIVE };

struct json_tok {
    enum json_type type;
    int start, end;     /* byte range in the text (strings: without quotes) */
};

struct json {
    const char *text;
    struct json_tok *t;
    int n;
};

/* Parse; returns false on malformed input or more than max tokens. */
bool json_parse(struct json *j, const char *text, size_t len, struct json_tok *toks, int max);

/* Index of the token after token i and all its children. */
int json_skip(const struct json *j, int i);
/* Value token of key in object token obj, or -1. */
int json_get(const struct json *j, int obj, const char *key);
/* Item k of array token arr, or -1. */
int json_item(const struct json *j, int arr, int k);

bool json_eq(const struct json *j, int i, const char *s);     /* string token equals s */
long json_int(const struct json *j, int i, long def);
bool json_bool(const struct json *j, int i, bool def);         /* true/false/1/0 */

/* Growing string for building replies. */
struct sbuf { char *p; size_t len, cap; bool failed; };
void sb_add(struct sbuf *b, const char *s);
void sb_addf(struct sbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sb_str(struct sbuf *b, const char *s);     /* quoted, escaped */
void sb_free(struct sbuf *b);

#endif
