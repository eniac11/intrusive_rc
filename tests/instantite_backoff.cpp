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

#include <gtest/gtest.h>
#include "backofftest.h"
INSTANTIATE_TEST_SUITE_P(
    BackoffStrategies,
    ContentionBackoffTest,
    ::testing::Values(BackoffMode::Yield, BackoffMode::SleepFor),
    [](const ::testing::TestParamInfo<BackoffMode>& info) {
    return info.param == BackoffMode::Yield ? "Yield" : "SleepFor";
    });
