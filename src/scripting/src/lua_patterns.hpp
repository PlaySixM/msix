// Lua pattern functions with a step budget (see lua_patterns.cpp).
#pragma once

#include "lua.h"

#include <cstdint>

/// Replacements for string.find, string.match, string.gmatch and string.gsub.
int msix_str_find(lua_State* L);
int msix_str_match(lua_State* L);
int msix_gmatch(lua_State* L);
int msix_str_gsub(lua_State* L);

namespace msix::script::detail {
/// Charges `steps` pattern-matching steps against the running script's instruction
/// budget and wall-clock deadline; raises a Lua error when the limit is exceeded.
/// Defined by the Lua runtime.
void charge_pattern_steps(lua_State* L, int steps);
} // namespace msix::script::detail
