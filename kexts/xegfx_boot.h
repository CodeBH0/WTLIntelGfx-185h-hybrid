#pragma once
#include <pexpert/pexpert.h>

static inline bool xegfx_boot_enabled()
{
    int enabled = 0;
    return PE_parse_boot_argn("xegfx", &enabled, sizeof enabled) && enabled == 1;
}
