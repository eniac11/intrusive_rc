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

#if defined(__has_feature) && (__has_feature(address_sanitzer))  || defined(__SANITIZE_ADDRESS__)
#  include <valgrind/valgrind.h>
#  define RC_HAS_SANITIZER 1
#else
#  define RC_HAS_SANITIZER 0
#endif

namespace rc {
    namespace test {
        inline bool is_running_on_sanitizer() noexcept {
            #if RC_HAS_SANITIZER
                return true;
            #else
            return false;
            #endif
        }
    } // namespace rc::test
}
