// Compile-only: every public `mip_concurrent` header, built with nothing but
// that target's own usage requirements.  A header that reaches for a HiGHS
// or mip-heuristics header fails this translation unit, because neither
// include directory is on its path (CLAUDE.md, Project Overview).

#include "exchange_pool.h"
#include "original_model.h"
#include "version.h"
