// Copies a DOL's sections into emulated memory and clears BSS.
#pragma once
#include <string>

#include "ppc_context.h"

namespace ppc {
// Returns false and sets err on failure. On success, entry receives the entry point.
bool load_dol(Context& ctx, const std::string& path, uint32_t& entry, std::string& err);
}  // namespace ppc
