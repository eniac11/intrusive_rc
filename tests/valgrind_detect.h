// Intrusive reference counting smartptr with explicit lifetime invalidation for all managed references
// Copyright (C) 2026  Hadley Epstein
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU Lesser General Public License as published by
// the Free Software Foundation, either version 3 of the License, or any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU Lesser General Public License for more details.
//
// You should have received a copy of the GNU Lesser General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.

#pragma once

#include <cstdlib>
#include <cstring>

#if defined(__has_include) && __has_include(<valgrind/valgrind.h>)
#  include <valgrind/valgrind.h>
#  define RC_HAS_VALGRIND_HEADER 1
#else
#  define RC_HAS_VALGRIND_HEADER 0
#endif

namespace rc {
    namespace test {
        inline bool is_running_on_valgrind() noexcept {
            #if RC_HAS_VALGRIND_HEADER
            if (RUNNING_ON_VALGRIND != 0) {
                return true;
            }
            #endif
            // Fallback if compiled without valgrind headers installed
            if (const char* ld_preload = std::getenv("LD_PRELOAD")) {
                if (std::strstr(ld_preload, "vgpreload") != nullptr) {
                    return true;
                }
            }
            return false;
        }
    } // namespace rc::test
}
