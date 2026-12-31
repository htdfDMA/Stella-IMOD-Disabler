#pragma once

// Central branding configuration.
// Override at build time via environment variables BRAND_NAME and BRAND_COLOR
// (see build.cmd), or by defining BRAND_NAME_STR / BRAND_COLOR_HEX.

#ifndef BRAND_NAME_STR
#define BRAND_NAME_STR "Stella"
#endif

#ifndef BRAND_COLOR_HEX
#define BRAND_COLOR_HEX "FF96C8"
#endif

#ifndef BRAND_TITLE_STR
#define BRAND_TITLE_STR "Stella IMOD Disabler"
#endif

#ifndef BRAND_EXE_STR
#define BRAND_EXE_STR "Stella IMOD Disabler.exe"
#endif

#ifndef RC_INVOKED
#define BRAND_WIDE_IMPL(x) L##x
#define BRAND_WIDE(x) BRAND_WIDE_IMPL(x)

#define APP_BRAND_NAME_W    BRAND_WIDE(BRAND_NAME_STR)
#define APP_TITLE_W         BRAND_WIDE(BRAND_NAME_STR) L" IMOD Disabler"
#define APP_TASK_NAME_W     BRAND_WIDE(BRAND_NAME_STR) L" IMOD Disabler"
#define APP_EXE_NAME_W      BRAND_WIDE(BRAND_NAME_STR) L" IMOD Disabler.exe"
#endif
