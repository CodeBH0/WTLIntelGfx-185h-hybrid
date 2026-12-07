#pragma once
#include <pexpert/pexpert.h>

static inline bool xegfx_boot_disabled()
{
    int off = 0;
    return PE_parse_boot_argn("-xegfxoff", &off, sizeof off) != 0;
}

static inline bool xegfx_fb_boot_enabled()
{
    int enabled = 0;
    return PE_parse_boot_argn("xegfx", &enabled, sizeof enabled) && enabled == 1;
}

static inline bool xegfx_boot_enabled()
{
    if (xegfx_boot_disabled())
        return false;
    return xegfx_fb_boot_enabled();
}
