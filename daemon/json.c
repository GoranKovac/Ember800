/* SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ilya Kuznetsov · Rooftop Studio */
#include "json.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------- reader ---------- */

bool json_parse(struct json *j, const char *s, size_t len, struct json_tok *t, int max)
{
    int n = 0;
    int stack[64];          /* open containers */
    int depth = 0;

    j->text = s;
    j->t = t;
    j->n = 0;

    for (size_t i = 0; i < len; i++) {
        const char c = s[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == ',' || c == ':') {
            continue;
        }
        if (c == '}' || c == ']') {
            if (!depth) return false;
            const int open = stack[--depth];
            if (t[open].type != (c == '}' ? JSON_OBJECT : JSON_ARRAY)) return false;
            t[open].end = (int)i + 1;
            continue;
        }
        if (n >= max) return false;
        struct json_tok *k = &t[n];
        if (c == '{' || c == '[') {
            if (depth >= (int)(sizeof stack / sizeof stack[0])) return false;
            *k = (struct json_tok){ c == '{' ? JSON_OBJECT : JSON_ARRAY, (int)i, -1 };
            stack[depth++] = n++;
            continue;
        }
        if (c == '"') {
            size_t e = i + 1;
            while (e < len && s[e] != '"') {
                if (s[e] == '\\') e++;
                e++;
            }
            if (e >= len) return false;
            *k = (struct json_tok){ JSON_STRING, (int)i + 1, (int)e };
            n++;
            i = e;
            continue;
        }
        size_t e = i;
        while (e < len && !strchr(" \t\r\n,:]}", s[e])) e++;
        *k = (struct json_tok){ JSON_PRIMITIVE, (int)i, (int)e };
        n++;
        i = e - 1;
    }
    if (depth) return false;
    j->n = n;
    return n > 0;
}

/* Containers are walked by byte range: a child starts before the end. */
int json_skip(const struct json *j, int i)
{
    if (i < 0 || i >= j->n) return j->n;
    const struct json_tok *t = &j->t[i];
    if (t->type != JSON_OBJECT && t->type != JSON_ARRAY) return i + 1;
    int k = i + 1;
    while (k < j->n && j->t[k].start < t->end) k++;
    return k;
}

int json_get(const struct json *j, int obj, const char *key)
{
    if (obj < 0 || obj >= j->n || j->t[obj].type != JSON_OBJECT) return -1;
    const int end = json_skip(j, obj);
    for (int k = obj + 1; k < end;) {
        const int val = k + 1;
        if (val >= end) return -1;
        if (json_eq(j, k, key)) return val;
        k = json_skip(j, val);
    }
    return -1;
}

int json_item(const struct json *j, int arr, int idx)
{
    if (arr < 0 || arr >= j->n || j->t[arr].type != JSON_ARRAY) return -1;
    const int end = json_skip(j, arr);
    int k = arr + 1;
    for (int n = 0; k < end; n++) {
        if (n == idx) return k;
        k = json_skip(j, k);
    }
    return -1;
}

bool json_eq(const struct json *j, int i, const char *s)
{
    if (i < 0 || i >= j->n || j->t[i].type != JSON_STRING) return false;
    const size_t n = (size_t)(j->t[i].end - j->t[i].start);
    return strlen(s) == n && memcmp(j->text + j->t[i].start, s, n) == 0;
}

long json_int(const struct json *j, int i, long def)
{
    if (i < 0 || i >= j->n || j->t[i].type != JSON_PRIMITIVE) return def;
    const char *p = j->text + j->t[i].start;
    if (*p == 't') return 1;
    if (*p == 'f' || *p == 'n') return 0;
    char *end;
    double v = strtod(p, &end);
    if (end == p) return def;
    return (long)v;
}

bool json_bool(const struct json *j, int i, bool def)
{
    return json_int(j, i, def ? 1 : 0) != 0;
}

/* ---------- writer ---------- */

static void sb_grow(struct sbuf *b, size_t need)
{
    if (b->failed || b->len + need + 1 <= b->cap) return;
    size_t cap = b->cap ? b->cap : 1024;
    while (cap < b->len + need + 1) cap *= 2;
    char *p = realloc(b->p, cap);
    if (!p) { b->failed = true; return; }
    b->p = p;
    b->cap = cap;
}

void sb_add(struct sbuf *b, const char *s)
{
    const size_t n = strlen(s);
    sb_grow(b, n);
    if (b->failed) return;
    memcpy(b->p + b->len, s, n + 1);
    b->len += n;
}

void sb_addf(struct sbuf *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char tmp[256];
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof tmp) { sb_add(b, tmp); return; }
    sb_grow(b, (size_t)n);
    if (b->failed) return;
    va_start(ap, fmt);
    vsnprintf(b->p + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}

void sb_str(struct sbuf *b, const char *s)
{
    sb_add(b, "\"");
    for (; *s; s++) {
        const unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') sb_addf(b, "\\%c", c);
        else if (c < 0x20) sb_addf(b, "\\u%04x", c);
        else { char ch[2] = { (char)c, 0 }; sb_add(b, ch); }
    }
    sb_add(b, "\"");
}

void sb_free(struct sbuf *b)
{
    free(b->p);
    *b = (struct sbuf){ 0 };
}
