/* See json.h. */
#include "json.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* ---- Writing ------------------------------------------------------------- */

void json_quote(FILE *f, const char *text)
{
    fputc('"', f);
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (*p == '"' || *p == '\\')
            fprintf(f, "\\%c", *p);
        else if (*p < 0x20 || *p == 0x7F)
            fprintf(f, "\\u%04x", *p);
        else
            fputc(*p, f);
    }
    fputc('"', f);
}

static void write_name(FILE *f, bool *first, const char *name)
{
    if (!*first)
        fputs(", ", f);
    *first = false;
    json_quote(f, name);
    fputs(": ", f);
}

void json_text(FILE *f, bool *first, const char *name, const char *value)
{
    write_name(f, first, name);
    json_quote(f, value);
}

void json_number(FILE *f, bool *first, const char *name, long long value)
{
    write_name(f, first, name);
    fprintf(f, "%lld", value);
}

/* ---- Reading ------------------------------------------------------------- */

static const char *skip_space(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    return p;
}

/* Read a quoted text. "out" may be NULL. Returns what follows, or NULL. */
static const char *read_text(const char *p, char *out, size_t size, bool *fits)
{
    size_t n = 0;
    if (*p++ != '"')
        return NULL;
    while (*p != '"') {
        unsigned char c = (unsigned char)*p++;
        if (c < 0x20)                        /* also the end of the input */
            return NULL;
        if (c == '\\') {
            c = (unsigned char)*p++;
            switch (c) {
            case '"': case '\\': case '/': break;
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'u': {
                char hex[5] = "";
                for (unsigned i = 0; i < 4 && p[i]; i++)
                    hex[i] = p[i];
                char *end;
                unsigned long value = strtoul(hex, &end, 16);
                if (strlen(hex) != 4 || end != hex + 4 || value == 0 ||
                    value > 0x7F)
                    return NULL;             /* we never write others */
                c = (unsigned char)value;
                p += 4;
                break;
            }
            default: return NULL;
            }
        }
        if (n + 1 < size)
            out[n] = (char)c;
        n++;
    }
    if (size > 0)
        out[n < size ? n : size - 1] = '\0';
    *fits = n < size;
    return p + 1;
}

/* Go through the whole object. Returns false if it is damaged. */
static bool walk(const char *p, const char *wanted, char *text, size_t size,
                 long long *number, bool *found)
{
    *found = false;
    p = skip_space(p);
    if (*p++ != '{')
        return false;
    p = skip_space(p);
    if (*p == '}')
        return *skip_space(p + 1) == '\0';
    for (;;) {
        char name[64];
        bool fits;
        p = read_text(skip_space(p), name, sizeof name, &fits);
        if (!p)
            return false;
        bool match = wanted && fits && strcmp(name, wanted) == 0;
        p = skip_space(p);
        if (*p++ != ':')
            return false;
        p = skip_space(p);
        if (*p == '"') {
            p = read_text(p, match ? text : NULL, match ? size : 0, &fits);
            if (!p)
                return false;
            if (match && text)
                *found = fits;
        } else if (strncmp(p, "true", 4) == 0 || strncmp(p, "false", 5) == 0) {
            if (match && number) {
                *number = *p == 't';
                *found = true;
            }
            p += *p == 't' ? 4 : 5;
        } else {
            char *end;
            errno = 0;
            long long value = strtoll(p, &end, 10);
            if (end == p || errno)
                return false;
            if (match && number) {
                *number = value;
                *found = true;
            }
            p = end;
        }
        p = skip_space(p);
        if (*p == '}')
            return *skip_space(p + 1) == '\0';
        if (*p++ != ',')
            return false;
    }
}

bool json_get_text(const char *object, const char *name, char *value,
                   size_t size)
{
    bool found;
    return walk(object, name, value, size, NULL, &found) && found;
}

bool json_get_number(const char *object, const char *name, long long *value)
{
    bool found;
    return walk(object, name, NULL, 0, value, &found) && found;
}

bool json_is_valid(const char *object)
{
    bool found;
    return walk(object, NULL, NULL, 0, NULL, &found);
}
