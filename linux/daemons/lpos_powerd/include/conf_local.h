/* SPDX-License-Identifier: MIT */
/*
 * rk3506-edge-lpos — Daemon-local flat INI reader for optional powerd overrides.
 *
 * liblpos_core owns the canonical `struct lpos_config` and its parser; new keys
 * introduced by lpos_powerd cannot be added there without touching files
 * outside this daemon's edit scope. This reader re-opens the same config file
 * and resolves extra flat keys, falling back to the supplied default when the
 * file/key is absent. The INI parser ignores `[section]` headers (same layout
 * as lpos_conf.c: one `key = value` per line, `#`/`;` comments).
 */
#ifndef LPOS_CONF_LOCAL_H
#define LPOS_CONF_LOCAL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

uint32_t powerd_conf_u32(const char *path, const char *key, uint32_t def);
int32_t  powerd_conf_i32(const char *path, const char *key, int32_t def);
int      powerd_conf_bool(const char *path, const char *key, int def);

#ifdef __cplusplus
}
#endif

#endif /* LPOS_CONF_LOCAL_H */
