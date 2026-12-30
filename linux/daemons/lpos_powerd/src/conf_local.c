/* SPDX-License-Identifier: MIT */
#include "conf_local.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static char *trim_ws(char *s)
{
    size_t n;
    while (*s && isspace((unsigned char)*s)) {
        s++;
    }
    n = strlen(s);
    while (n > 0U && isspace((unsigned char)s[n - 1U])) {
        s[--n] = '\0';
    }
    return s;
}

static const char *conf_lookup(const char *path, const char *key)
{
    static char line[256];
    FILE *fp;

    if (!path || path[0] == '\0' || !key || key[0] == '\0') {
        return NULL;
    }
    fp = fopen(path, "r");
    if (!fp) {
        return NULL;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        char *p = trim_ws(line);
        char *eq;
        char *k;
        char *v;

        if (*p == '\0' || *p == '#' || *p == ';' || *p == '[') {
            continue;
        }
        eq = strchr(p, '=');
        if (!eq) {
            continue;
        }
    *eq = '\0';
        k = trim_ws(p);
        v = trim_ws(eq + 1);
        if (strcmp(k, key) == 0) {
            fclose(fp);
            return v;
        }
    }
    fclose(fp);
    return NULL;
}

uint32_t powerd_conf_u32(const char *path, const char *key, uint32_t def)
{
    const char *v = conf_lookup(path, key);
    unsigned long val;
    char *end;

    if (!v || v[0] == '\0') {
        return def;
    }
    errno = 0;
    val = strtoul(v, &end, 10);
    if (errno != 0 || end == v) {
        return def;
    }
    return (uint32_t)val;
}

int32_t powerd_conf_i32(const char *path, const char *key, int32_t def)
{
    const char *v = conf_lookup(path, key);
    long val;
    char *end;

    if (!v || v[0] == '\0') {
        return def;
    }
    errno = 0;
    val = strtol(v, &end, 10);
    if (errno != 0 || end == v) {
        return def;
    }
    return (int32_t)val;
}

int powerd_conf_bool(const char *path, const char *key, int def)
{
    const char *v = conf_lookup(path, key);

    if (!v || v[0] == '\0') {
        return def;
    }
    if (v[0] == '1' || strcasecmp(v, "true") == 0 || strcasecmp(v, "on") == 0) {
        return 1;
    }
    if (v[0] == '0' || strcasecmp(v, "false") == 0 || strcasecmp(v, "off") == 0) {
        return 0;
    }
    return def;
}
