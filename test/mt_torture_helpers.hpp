/*
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Shared helpers for multi-threaded Block / Slab / Pool torture tests and
 * suite-wide MT worker sizing.
 *
 * Thread count (same idea as bench `--threads=N`):
 *   CLI:  ./tester --threads=N …
 *   env:  SPALLOCATOR_TEST_THREADS=N
 *   default: hardware_concurrency() * 8 / 10
 * CLI wins over env when both are set; values < 1 are ignored.
 *
 * Soak knobs: SPALLOCATOR_TORTURE_ROUNDS, SPALLOCATOR_TORTURE_STAGGER_US.
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace spa_mt_torture
{

inline std::size_t envSizeT(const char* name, std::size_t fallback) noexcept
{
    const char* raw = std::getenv(name);
    if (raw == nullptr || raw[0] == '\0')
    {
        return fallback;
    }
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(raw, &end, 10);
    if (end == raw || (end != nullptr && *end != '\0'))
    {
        return fallback;
    }
    return static_cast<std::size_t>(parsed);
}

// Absolute round/step budget override. When unset, each suite uses its CI default.
inline std::size_t tortureRounds(std::size_t ci_default) noexcept
{
    return envSizeT("SPALLOCATOR_TORTURE_ROUNDS", ci_default);
}

// Max microsecond sleep for stagger pauses (0 = yield-only with rare 0-us sleeps).
inline std::size_t tortureStaggerUs() noexcept
{
    return envSizeT("SPALLOCATOR_TORTURE_STAGGER_US", 0);
}

namespace detail
{
    // 0 means "no CLI override".
    inline std::atomic<std::size_t>& cliTestThreads() noexcept
    {
        static std::atomic<std::size_t> value{0};
        return value;
    }
} // namespace detail

// Historical MultiThreadTest used hw*8/10; clamp so 0-/1-core hosts still get ≥1
// (integer division otherwise yields 0 and ASSERT_GT fails the suite).
inline std::size_t defaultTestThreads() noexcept
{
    const std::size_t scaled = std::thread::hardware_concurrency() * 8 / 10;
    return scaled >= 1 ? scaled : 1;
}

// Suite-wide MT worker count: CLI --threads=N, else SPALLOCATOR_TEST_THREADS,
// else defaultTestThreads() (hw*8/10, minimum 1).
inline std::size_t configuredTestThreads() noexcept
{
    const std::size_t cli = detail::cliTestThreads().load(std::memory_order_relaxed);
    if (cli >= 1)
    {
        return cli;
    }
    const std::size_t from_env = envSizeT("SPALLOCATOR_TEST_THREADS", 0);
    if (from_env >= 1)
    {
        return from_env;
    }
    return defaultTestThreads();
}

// Strip `--threads=N` from argv (bench-style) before InitGoogleTest.
inline void applyTestThreadArgs(int& argc, char** argv) noexcept
{
    if (argv == nullptr || argc < 1)
    {
        return;
    }
    int out = 1;
    for (int i = 1; i < argc; ++i)
    {
        const char* raw = argv[i];
        const std::string_view a = raw != nullptr ? std::string_view{raw} : std::string_view{};
        constexpr std::string_view kPrefix = "--threads=";
        if (a.size() > kPrefix.size() && a.compare(0, kPrefix.size(), kPrefix) == 0)
        {
            char* end = nullptr;
            const unsigned long long parsed =
                std::strtoull(a.data() + kPrefix.size(), &end, 10);
            if (end != a.data() + kPrefix.size() &&
                (end == nullptr || *end == '\0') && parsed >= 1ull)
            {
                detail::cliTestThreads().store(static_cast<std::size_t>(parsed),
                                               std::memory_order_relaxed);
            }
            continue; // drop even if parse failed so gtest never sees it
        }
        argv[out++] = argv[i];
    }
    argv[out] = nullptr;
    argc = out;
}

inline std::uint32_t threadSeed(std::size_t thread_index, std::uint32_t base) noexcept
{
    return static_cast<std::uint32_t>(base + thread_index * 7919u);
}

inline void staggerPause(std::mt19937& gen) noexcept
{
    // Prefer yield; occasional short sleep widens timing holes without CI flake.
    if ((gen() & 7u) != 0u)
    {
        std::this_thread::yield();
        return;
    }
    const std::size_t max_us = tortureStaggerUs();
    if (max_us == 0)
    {
        std::this_thread::yield();
        return;
    }
    const std::size_t us = 1u + static_cast<std::size_t>(gen() % max_us);
    std::this_thread::sleep_for(std::chrono::microseconds(us));
}

struct LiveTagged
{
    std::byte* ptr{nullptr};
    std::size_t size{0};
    std::uint8_t tag{0};
};

struct LiveSlot
{
    std::size_t slot{0};
    std::uint8_t tag{0};
};

inline void paintSentinel(std::byte* ptr, std::size_t size, std::uint8_t tag) noexcept
{
    ptr[0] = static_cast<std::byte>(tag);
    if (size > 1)
    {
        ptr[size - 1] = static_cast<std::byte>(tag);
    }
}

inline bool checkSentinel(const std::byte* ptr, std::size_t size, std::uint8_t tag) noexcept
{
    if (static_cast<std::uint8_t>(ptr[0]) != tag)
    {
        return false;
    }
    if (size > 1 && static_cast<std::uint8_t>(ptr[size - 1]) != tag)
    {
        return false;
    }
    return true;
}

// Fail-closed worker diagnostics (same idea as TrimStorm).
struct FailState
{
    std::mutex mu;
    std::string msg;
    std::atomic<bool> failed{false};

    void record(std::string_view text)
    {
        failed.store(true, std::memory_order_relaxed);
        std::lock_guard<std::mutex> g(mu);
        if (msg.empty())
        {
            msg.assign(text.begin(), text.end());
        }
    }

    void record(const std::exception& ex)
    {
        record(std::string_view{ex.what()});
    }

    bool ok() const noexcept
    {
        return !failed.load(std::memory_order_relaxed);
    }
};

inline void shuffleFreeOrder(std::vector<LiveTagged>& live, std::mt19937& gen)
{
    std::shuffle(live.begin(), live.end(), gen);
}

template<typename T>
inline void shuffleInPlace(std::vector<T>& live, std::mt19937& gen)
{
    std::shuffle(live.begin(), live.end(), gen);
}

} // namespace spa_mt_torture
