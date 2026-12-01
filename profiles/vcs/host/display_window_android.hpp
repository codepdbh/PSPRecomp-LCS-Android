#pragma once

#include "display_window.hpp"

#include <android/native_window.h>

#include <cstddef>
#include <cstdint>

namespace vcs {
void display_window_set_surface(ANativeWindow *window) noexcept;
void display_window_set_input(const HostInputState &input) noexcept;
// Camera, the second stick the PSP lacks (see vcs_camera_input.hpp). Motion is
// relative -- a finger dragged across the screen, or a captured mouse -- in
// mouse-count units, accumulated until the game next polls. The stick is a
// controller's right stick, -127..127 with up positive, and wins while held.
void display_window_add_camera_motion(float dx, float dy) noexcept;
void display_window_set_camera_stick(int x, int y) noexcept;

// For the Vulkan presenter (ge_gpu_backend_vulkan.cpp), on the game thread.
// Returns true when the surface changed since `generation`, updating it, and
// hands out the new window with a reference the caller releases (nullptr when
// the surface went away).
bool display_window_surface_changed(std::uint64_t &generation, ANativeWindow *&window) noexcept;
// A frame reached the screen; the first one tells the app the game is up.
void display_window_note_frame_presented() noexcept;
} // namespace vcs

// Vulkan presentation of a CPU frame (menus, loading screens): true when the
// backend owns the window through a swapchain and showed it.
namespace vcs {
bool ge_gpu_backend_present_rgba(const std::byte *pixels, std::uint32_t width,
                                 std::uint32_t height) noexcept;
} // namespace vcs
