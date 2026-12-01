#include "vulkan_driver_android.hpp"

#include "volk.h"

#include <android/log.h>
#include <dlfcn.h>

#include <fstream>
#include <mutex>
#include <utility>

#if defined(VCS_HAVE_ADRENOTOOLS)
#include <adrenotools/driver.h>
#endif

namespace vcs {
namespace {
constexpr char kLogTag[] = "VCSVulkan";

std::mutex g_mutex;
std::string g_driver_dir, g_library_name, g_hook_dir;
// The adrenotools loader stays open for the life of the process: the driver
// is chosen once per run, and a restart picks up a different one.
void *g_custom_loader{};
bool g_custom_active{};
bool g_custom_failed{};
std::string g_device_summary;

bool load_system_locked(std::string &error) {
    g_custom_active = false;
    if (volkInitialize() != VK_SUCCESS) {
        error = "Vulkan is not available on this device";
        return false;
    }
    return true;
}

bool load_custom_locked() {
#if defined(VCS_HAVE_ADRENOTOOLS)
    if (g_custom_loader == nullptr) {
        g_custom_loader = adrenotools_open_libvulkan(
            RTLD_NOW | RTLD_LOCAL, ADRENOTOOLS_DRIVER_CUSTOM, nullptr, g_hook_dir.c_str(),
            g_driver_dir.c_str(), g_library_name.c_str(), nullptr, nullptr);
        if (g_custom_loader == nullptr) {
            __android_log_print(ANDROID_LOG_WARN, kLogTag,
                "adrenotools could not load %s%s", g_driver_dir.c_str(), g_library_name.c_str());
            return false;
        }
    }
    const auto get_instance_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        dlsym(g_custom_loader, "vkGetInstanceProcAddr"));
    if (get_instance_proc == nullptr) {
        __android_log_print(ANDROID_LOG_WARN, kLogTag, "custom driver has no vkGetInstanceProcAddr");
        return false;
    }
    volkInitializeCustom(get_instance_proc);
    g_custom_active = true;
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "Custom Vulkan driver loaded: %s%s",
                        g_driver_dir.c_str(), g_library_name.c_str());
    return true;
#else
    __android_log_print(ANDROID_LOG_WARN, kLogTag,
                        "custom Vulkan drivers are not supported in this build (arm64 only)");
    return false;
#endif
}
} // namespace

void set_vulkan_custom_driver(std::string driver_dir, std::string library_name,
                              std::string hook_dir) {
    std::lock_guard lock(g_mutex);
    g_driver_dir = std::move(driver_dir);
    g_library_name = std::move(library_name);
    g_hook_dir = std::move(hook_dir);
}

bool load_vulkan_driver(std::string &error) {
    std::lock_guard lock(g_mutex);
    g_custom_failed = false;
    if (!g_driver_dir.empty() && !g_library_name.empty()) {
        if (load_custom_locked()) return true;
        g_custom_failed = true;
    }
    return load_system_locked(error);
}

bool fall_back_to_system_vulkan_driver(std::string &error) {
    std::lock_guard lock(g_mutex);
    g_custom_failed = true;
    return load_system_locked(error);
}

void confirm_vulkan_custom_driver() {
    std::lock_guard lock(g_mutex);
    if (!g_custom_active) return;
    // The linker may report the folder as /data/data/... or /data/user/0/...,
    // so match on ".../gpu_drivers/<package>/<library>" only.
    std::string folder = g_driver_dir;
    while (!folder.empty() && folder.back() == '/') folder.pop_back();
    const std::string needle =
        folder.substr(folder.find_last_of('/') == std::string::npos ? 0 : folder.find_last_of('/')) +
        "/" + g_library_name;
    std::ifstream maps("/proc/self/maps");
    for (std::string line; std::getline(maps, line);)
        if (line.find(needle) != std::string::npos) return;
    __android_log_print(ANDROID_LOG_WARN, kLogTag,
                        "custom driver %s is not loaded; the system driver is running", needle.c_str());
    g_custom_active = false;
    g_custom_failed = true;
}

bool vulkan_custom_driver_failed() noexcept {
    std::lock_guard lock(g_mutex);
    return g_custom_failed;
}

bool vulkan_custom_driver_active() noexcept {
    std::lock_guard lock(g_mutex);
    return g_custom_active;
}

void set_vulkan_device_summary(std::string summary) {
    std::lock_guard lock(g_mutex);
    g_device_summary = std::move(summary);
}

std::string vulkan_device_summary() {
    std::lock_guard lock(g_mutex);
    return g_device_summary;
}

} // namespace vcs
