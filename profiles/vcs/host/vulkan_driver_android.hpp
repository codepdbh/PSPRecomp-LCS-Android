#pragma once

// Which Vulkan driver the Android renderer runs on: the system one, or a
// user-installed driver package (Turnip, a newer Qualcomm build) loaded with
// libadrenotools in its own linker namespace. The Vulkan backend calls every
// vk* function through volk, so it does not care which one it got.

#include <string>

namespace vcs {

/**
 * Asks for a custom driver on the next load. `driver_dir` is the private folder
 * holding the package (ending in '/'), `library_name` the driver's .so in it,
 * `hook_dir` the app's nativeLibraryDir (ending in '/'), where adrenotools'
 * hook libraries are installed. An empty `driver_dir` means the system driver.
 */
void set_vulkan_custom_driver(std::string driver_dir, std::string library_name,
                              std::string hook_dir);

/**
 * Points volk at a Vulkan loader: the requested custom driver when one was set
 * and it loads, otherwise the system driver. False only when not even the
 * system Vulkan library is available.
 */
bool load_vulkan_driver(std::string &error);

/** Drops a custom driver that loaded but could not create a device, and loads the system one. */
bool fall_back_to_system_vulkan_driver(std::string &error);

/**
 * Call once the device exists. adrenotools quietly loads the system driver when
 * the custom one cannot be opened (a broken or wrong-architecture .so), so this
 * checks that the custom library is really mapped into the process, and records
 * a fallback when it is not.
 */
void confirm_vulkan_custom_driver();

/** True when a custom driver was asked for and the system driver is in use instead. */
bool vulkan_custom_driver_failed() noexcept;

/** True while the custom driver is the one in use. */
bool vulkan_custom_driver_active() noexcept;

/** The renderer's GPU and Vulkan version, for the settings screen; empty until it starts. */
void set_vulkan_device_summary(std::string summary);
std::string vulkan_device_summary();

} // namespace vcs
