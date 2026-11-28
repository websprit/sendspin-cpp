// Copyright 2026 Sendspin Contributors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/// @file time.h
/// @brief Platform-abstracted raw monotonic time source providing microsecond resolution

#pragma once

#include <cstdint>

#ifdef ESP_PLATFORM

#include <esp_timer.h>

namespace sendspin {

/// @brief Returns monotonic time in microseconds
/// @return Microseconds elapsed since boot.
inline int64_t platform_time_us() {
    return esp_timer_get_time();
}

}  // namespace sendspin

#elif defined(__linux__)

#include <chrono>
#include <ctime>

namespace sendspin {

/// @brief Returns raw monotonic time in microseconds (Linux CLOCK_MONOTONIC_RAW)
/// Immune to NTP/adjtime frequency slewing so multi-room clock sync tracks the crystal directly.
inline int64_t platform_time_us() {
    struct timespec ts {};
#ifdef CLOCK_MONOTONIC_RAW
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &ts) == 0) {
        return static_cast<int64_t>(ts.tv_sec) * 1000000LL +
               static_cast<int64_t>(ts.tv_nsec) / 1000LL;
    }
#endif
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return static_cast<int64_t>(ts.tv_sec) * 1000000LL +
               static_cast<int64_t>(ts.tv_nsec) / 1000LL;
    }
    auto now = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
}

}  // namespace sendspin

#elif defined(__APPLE__)

#include <chrono>
#include <ctime>

namespace sendspin {

/// @brief Returns raw monotonic time in microseconds (macOS CLOCK_UPTIME_RAW)
/// Immune to NTP/adjtime frequency slewing.
inline int64_t platform_time_us() {
    struct timespec ts {};
#ifdef CLOCK_UPTIME_RAW
    if (clock_gettime(CLOCK_UPTIME_RAW, &ts) == 0) {
        return static_cast<int64_t>(ts.tv_sec) * 1000000LL +
               static_cast<int64_t>(ts.tv_nsec) / 1000LL;
    }
#endif
    auto now = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
}

}  // namespace sendspin

#else  // Generic Host

#include <chrono>

namespace sendspin {

/// @brief Returns monotonic time in microseconds
/// @return Microseconds elapsed since an arbitrary epoch (steady_clock).
inline int64_t platform_time_us() {
    auto now = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
}

}  // namespace sendspin

#endif  // ESP_PLATFORM
