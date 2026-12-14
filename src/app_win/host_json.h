#pragma once
#include <windows.h>


typedef struct {
    wchar_t *buf;
    size_t   cap;
    size_t   len;
    int      count;  /* number of key-value pairs at current level */
} JsonBuilder;

void jb_init(JsonBuilder *jb, wchar_t *buf, size_t cap);
void jb_object_begin(JsonBuilder *jb);
void jb_object_end(JsonBuilder *jb);
void jb_array_begin(JsonBuilder *jb, const wchar_t *key);
void jb_array_end(JsonBuilder *jb);
void jb_string(JsonBuilder *jb, const wchar_t *key, const wchar_t *val);
void jb_int(JsonBuilder *jb, const wchar_t *key, int val);
void jb_bool(JsonBuilder *jb, const wchar_t *key, BOOL val);

/* Low-level append helpers (for building raw JSON arrays, etc.) */
void jb_append(JsonBuilder *jb, const wchar_t *s);
void jb_append_escaped(JsonBuilder *jb, const wchar_t *s);

/* ---- Simple JSON parser ---- */

BOOL json_has_key(const wchar_t *json, const wchar_t *key);

/* Extract a string value for a given key from a JSON string.
   Returns TRUE if found. out is null-terminated. */
BOOL json_get_string(const wchar_t *json, const wchar_t *key,
                     wchar_t *out, size_t out_len);

/* Extract an integer value for a given key. Returns TRUE if found. */
BOOL json_get_int(const wchar_t *json, const wchar_t *key, int *out);

/* Extract a boolean value for a given key. Returns TRUE if found. */
BOOL json_get_bool(const wchar_t *json, const wchar_t *key, BOOL *out);

