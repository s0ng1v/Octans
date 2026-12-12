#ifndef OCTANS_DIAG_H
#define OCTANS_DIAG_H

#include <stddef.h>
#include <wchar.h>

#include "octans_core.h"

typedef struct octans_diag_opts {
    const wchar_t *brand_hint;
    const wchar_t *model_hint;
    int conn_hint;
    int kind;
    int ble_listen_ms;
} octans_diag_opts_t;

/* Cached state only. Diagnostics must never trigger a protocol poll. */
int octans_diag_cache_ready(const octans_engine_t *eng, size_t *loaded_rules);
const char *octans_diag_power_name(octans_power_state_t state);

/** Pure hint matcher: brand is case-insensitive substring; model words need >= 3 chars. */
int octans_diag_hint_matches(const wchar_t *manufacturer, const wchar_t *product,
                             const wchar_t *brand_hint, const wchar_t *model_hint);

int octans_engine_collect_diagnostics(octans_engine_t *eng,
                                      const octans_diag_opts_t *opts,
                                      char *buf,
                                      size_t cap);

#endif
