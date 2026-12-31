#pragma once

#ifdef __cplusplus
#include <intrin.h>
// FAST_FAIL_INVALID_ARG, used for fatal STL precondition violations.
#define _MSVC_STL_DOOM_FUNCTION(message) __fastfail(5)
#endif
