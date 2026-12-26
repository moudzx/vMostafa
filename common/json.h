/*
 * The small part of JSON that this project needs: objects whose values are
 * texts, whole numbers, true or false. There are no nested objects.
 */
#ifndef JSON_H
#define JSON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

/* Write one member, with a comma in front unless it is the first one. */
void json_text(FILE *f, bool *first, const char *name, const char *value);
void json_number(FILE *f, bool *first, const char *name, long long value);
void json_quote(FILE *f, const char *text);

/* Find a member. Returns false if the object is damaged, if it has no such
 * member, or if the value has another type or does not fit. */
bool json_get_text(const char *object, const char *name, char *value,
                   size_t size);
bool json_get_number(const char *object, const char *name, long long *value);
bool json_is_valid(const char *object);

#endif
