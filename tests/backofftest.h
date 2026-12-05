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
#include "valgrind_detect.h"
#include "sanitizer_detect.h"

#include <gtest/gtest.h>

enum class BackoffMode {
    Yield,
    SleepFor
};

inline void PrintTo(BackoffMode mode, std::ostream* os) {
    switch (mode) {
    case BackoffMode::Yield:   *os << "Yield"; break;
    case BackoffMode::SleepFor: *os << "SleepFor"; break;
    }
}

inline void thread_backoff(BackoffMode mode) {
    if (mode == BackoffMode::Yield) {
        std::this_thread::yield();
    } else {
        std::this_thread::sleep_for(std::chrono::microseconds(1));
    }
}

class ContentionBackoffTest : public ::testing::TestWithParam<BackoffMode> {
    protected:
        void SetUp() override {
            if (GetParam() == BackoffMode::Yield && rc::test::is_running_on_valgrind()) {
                GTEST_SKIP() << "std::this_thread::yield() is a no-op under Valgrind's serialized scheduler";
            }
            if (GetParam() == BackoffMode::Yield && rc::test::is_running_on_sanitizer()) {
                GTEST_SKIP() << "std::this_thread::yield() is a no-op under Google Sanitizer's";
            }
        }
};