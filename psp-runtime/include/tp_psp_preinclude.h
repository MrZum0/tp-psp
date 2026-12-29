#pragma once

#include <cassert>
#include <cctype>
#include <cstring>
#include <locale>
#include <memory>
#include <string>

#include <dolphin/types.h>
#include <dolphin/os.h>
#include <dolphin/ar.h>
#include "global.h"
#include "helpers/string.hpp"
#include "dusk/settings.h"

/* Newlib <ctype.h> defines _C as a bitmask macro, which collides with dEvLib_callback_c::_C */
#ifdef _C
#undef _C
#endif

#ifdef __cplusplus
extern "C" {
#endif
void GXPeekZ(u16 x, u16 y, u32* z);
#ifdef __cplusplus
}
#endif
