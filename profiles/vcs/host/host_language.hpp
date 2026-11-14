#pragma once

// The language of the few messages the host shows the player (status line,
// save-state results). Spanish unless a front end switches it: the Android app
// sets it from the system language at startup, like its own resources.

#include <atomic>

namespace vcs {

inline std::atomic_bool g_host_language_english{false};

inline void set_host_language_english(bool english) noexcept {
    g_host_language_english.store(english, std::memory_order_relaxed);
}

/** The message in the host's language. */
inline const char *host_text(const char *spanish, const char *english) noexcept {
    return g_host_language_english.load(std::memory_order_relaxed) ? english : spanish;
}

} // namespace vcs
