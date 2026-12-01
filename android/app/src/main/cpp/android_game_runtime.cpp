#include "display_window_android.hpp"
#include "audio_output.hpp"
#include "host_language.hpp"
#include "ge_gpu_backend.hpp"
#include "psprecomp/common.hpp"
#include "psprecomp/elf32.hpp"
#include "psprecomp/runtime.hpp"
#include "psprecomp/sha256.hpp"
#include "vcs_config.hpp"
#include "vcs_game_fs.hpp"
#include "vcs_hdr_post.hpp"
#include "vcs_project2dfx.hpp"
#include "vcs_profile.hpp"
#include "vcs_runtime_log.hpp"
#include "vulkan_driver_android.hpp"

#include <android/log.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <sched.h>
#include <sys/resource.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
constexpr char kLogTag[] = "VCSAndroid";
std::mutex g_state_mutex;
std::mutex g_thread_mutex;
std::string g_status;
std::thread g_game_thread;
std::atomic<psprecomp::Runtime *> g_runtime{};
std::atomic_bool g_stop_requested{};
std::atomic_bool g_game_started{};
// Set at the first presented frame, cleared when the game thread ends.
std::atomic_bool g_game_running{};

void set_status(std::string status) {
    std::lock_guard lock(g_state_mutex);
    g_status = std::move(status);
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "%s", g_status.c_str());
}

std::string java_string(JNIEnv *env, jstring value) {
    if (value == nullptr) return {};
    const char *utf = env->GetStringUTFChars(value, nullptr);
    if (utf == nullptr) return {};
    std::string result(utf);
    env->ReleaseStringUTFChars(value, utf);
    return result;
}

// The recompiled game is one busy thread, and every millisecond it spends on a
// slow core is a frame the limiter has to jump over. Pin it to the fastest
// cluster (the prime cores: two at 4.47 GHz against six at 3.53 on a Snapdragon
// 8 Elite) and raise its priority, so the scheduler cannot park it on a slower
// core in the middle of a heavy scene.
void tune_game_thread() {
    std::vector<std::pair<int, long>> cores;
    for (int cpu = 0; cpu < 32; ++cpu) {
        std::ifstream file("/sys/devices/system/cpu/cpu" + std::to_string(cpu) +
                           "/cpufreq/cpuinfo_max_freq");
        long frequency = 0;
        if (file >> frequency) cores.emplace_back(cpu, frequency);
    }
    long fastest = 0;
    for (const auto &[cpu, frequency] : cores) fastest = std::max(fastest, frequency);
    cpu_set_t set;
    CPU_ZERO(&set);
    int chosen = 0;
    // The top cluster, widened to the next one on chips with a single prime core.
    for (const double share : {0.90, 0.70}) {
        CPU_ZERO(&set);
        chosen = 0;
        for (const auto &[cpu, frequency] : cores) {
            if (frequency >= static_cast<long>(fastest * share)) {
                CPU_SET(cpu, &set);
                ++chosen;
            }
        }
        if (chosen >= 2) break;
    }
    const bool pinned = chosen > 0 && sched_setaffinity(0, sizeof(set), &set) == 0;
    // -8 is Android's THREAD_PRIORITY_URGENT_DISPLAY, which apps may use.
    const bool raised = setpriority(PRIO_PROCESS, 0, -8) == 0;
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "game thread: %d fastest cores (%ld kHz) %s, priority %s",
                        chosen, fastest, pinned ? "pinned" : "not pinned", raised ? "raised" : "unchanged");
}

// image_fd >= 0: the game is read from that disc image, mounted at `root`, and
// `decrypted_elf` is its executable decrypted by the app. Otherwise `root` is
// an unpacked PSP_GAME folder holding the executable itself.
void run_game(std::filesystem::path root, std::filesystem::path app_data, int image_fd,
              std::filesystem::path decrypted_elf) {
    try {
        if (image_fd >= 0) {
            std::string error;
            if (!vcs::game_fs::mount_image(image_fd, root, error)) {
                set_status(std::string(vcs::host_text("No se pudo abrir la imagen del juego: ",
                                                      "Could not open the game image: ")) + error);
                g_game_started.store(false, std::memory_order_release);
                return;
            }
            __android_log_print(ANDROID_LOG_INFO, kLogTag, "game read from its disc image, mounted at %s",
                                root.string().c_str());
        } else {
            vcs::game_fs::set_game_root(root);
        }
        const std::filesystem::path elf_path = !decrypted_elf.empty()
            ? decrypted_elf : root / "PSP_GAME/SYSDIR/EBOOT_DECRYPTED.ELF";
#if defined(PSPRECOMP_TITLE_LCS)
        constexpr char kFolder[] = "LCS";
        constexpr char kTitle[] = "Grand Theft Auto: Liberty City Stories";
        // One file from each part of the disc layout, as a completeness check.
        const std::filesystem::path required[] = {
            root / "PSP_GAME/USRDIR/ENTRIES.DAT", root / "PSP_GAME/USRDIR/DATA"};
#else
        constexpr char kFolder[] = "VCS";
        constexpr char kTitle[] = "Grand Theft Auto: Vice City Stories";
        const std::filesystem::path required[] = {
            root / "PSP_GAME/USRDIR/RUNDATA/PSP/MOVIES/LOGO.PMF",
            root / "PSP_GAME/USRDIR/RUNDATA/PSP/MOVIES/TITLES.PMF"};
#endif
        if (!std::filesystem::is_regular_file(elf_path)) {
            set_status(std::string(vcs::host_text("No encuentro EBOOT_DECRYPTED.ELF en Memoria interna/",
                                                  "EBOOT_DECRYPTED.ELF not found in Internal storage/")) +
                       kFolder + "/PSP_GAME/SYSDIR.");
            g_game_started.store(false, std::memory_order_release);
            return;
        }
        for (const auto &path : required) {
            const bool present = vcs::game_fs::inside(path) ? vcs::game_fs::stat(path).has_value()
                                                            : std::filesystem::exists(path);
            if (!present) {
                set_status(vcs::host_text("La carpeta ", "The ") + std::string(kFolder) +
                           vcs::host_text(" está incompleta: falta ", " folder is incomplete: missing ") +
                           path.filename().string() + ".");
                g_game_started.store(false, std::memory_order_release);
                return;
            }
        }

        set_status(std::string(vcs::host_text("Cargando ", "Loading ")) + kTitle + "…");
        vcs::initialize_vcs_configuration(app_data);
        const vcs::VcsConfiguration &configuration = vcs::vcs_configuration();
        vcs::runtime_log_initialize(configuration);
        psprecomp::Elf32Image elf = psprecomp::Elf32Image::from_file(elf_path);
        auto runtime = std::make_unique<psprecomp::Runtime>(32u * 1024u * 1024u);
        runtime->set_game_root(root);
        const auto relocations = elf.load_and_relocate(
            runtime->memory(), psprecomp::kDefaultPspUserLoadBase);
        std::uint64_t image_end = 0u;
        for (std::size_t index = 0; index < elf.segments().size(); ++index) {
            const auto &segment = elf.segments()[index];
            if (segment.type != 1u) continue;
            const std::uint64_t start = elf.segment_runtime_address(
                index, psprecomp::kDefaultPspUserLoadBase);
            image_end = std::max(image_end, start + segment.memory_size);
        }
        if (image_end == 0u || image_end > 0x0A000000ull)
            throw psprecomp::Error(vcs::host_text("La imagen ELF tiene un tamaño de carga no válido.",
                                                  "The ELF image has an invalid load size."));
        const auto arena_start = static_cast<std::uint32_t>((image_end + 0xFFu) & ~0xFFull);

        psprecomp::register_generated_functions(*runtime);
        vcs::install_project2dfx(*runtime, configuration.source_path, 0u);
        vcs::hdr_post_configure(configuration.source_path);
        vcs::install_profile(*runtime, arena_start);
        std::string backend_error;
        if (!vcs::initialize_ge_gpu_backend(backend_error))
            throw psprecomp::Error(backend_error);
        if (runtime->function_count() == 0u)
            throw psprecomp::Error(vcs::host_text("No se enlazaron funciones AOT del juego.",
                                                  "No AOT game functions were linked."));
        if (const auto module = elf.find_module_info(
                runtime->memory(), psprecomp::kDefaultPspUserLoadBase)) {
            runtime->cpu().set_gpr(28, module->gp);
        } else {
            throw psprecomp::Error(vcs::host_text("No se encontró el módulo PSP dentro del ELF.",
                                                  "No PSP module found in the ELF."));
        }
        runtime->cpu().set_gpr(31, 0u);
        runtime->cpu().set_gpr(4, 0u);
        runtime->cpu().set_gpr(5, 0u);

        __android_log_print(ANDROID_LOG_INFO, kLogTag,
            "ELF=%s entry=%08x relocs=%u invalid=%u functions=%zu sha256=%s",
            elf_path.c_str(), elf.runtime_entry(), relocations.total,
            relocations.invalid, runtime->function_count(),
            psprecomp::sha256_file(elf_path).c_str());
        set_status(vcs::host_text("Iniciando el juego… La primera carga puede tardar un poco.",
                                  "Starting the game… The first load can take a while."));
        vcs::display_window_start();
        vcs::install_display_heartbeat();
        vcs::install_starvation_preemption();
        g_runtime.store(runtime.get(), std::memory_order_release);
        if (g_stop_requested.load(std::memory_order_acquire)) runtime->request_stop();
        std::atomic_bool progress_monitor_stop{};
        std::thread progress_monitor([&progress_monitor_stop] {
            std::uint32_t previous_pc = 0u;
            while (!progress_monitor_stop.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::seconds(5));
                if (progress_monitor_stop.load(std::memory_order_acquire)) break;
                const std::uint32_t pc = psprecomp::runtime_dispatch_pc();
                __android_log_print(ANDROID_LOG_INFO, kLogTag,
                    "boot progress guest_pc=%08x %s", pc,
                    pc == previous_pc ? "(same outer-dispatch PC)" : "(advancing)");
                previous_pc = pc;
            }
        });
        // After the Vulkan device exists, so its driver threads (created from
        // this one) do not inherit the pinning and crowd the same cores.
        tune_game_thread();
        runtime->run(elf.runtime_entry(), 4'000'000'000ull);
        progress_monitor_stop.store(true, std::memory_order_release);
        if (progress_monitor.joinable()) progress_monitor.join();
        g_runtime.store(nullptr, std::memory_order_release);
        vcs::display_window_shutdown();
        vcs::shutdown_ge_gpu_backend();
        vcs::audio_output_shutdown();
        vcs::runtime_log_shutdown();
        g_game_running.store(false, std::memory_order_release);
        set_status(runtime->stop_reason().empty()
            ? std::string(vcs::host_text("El juego se detuvo.", "The game stopped."))
            : vcs::host_text("El juego se detuvo: ", "The game stopped: ") + runtime->stop_reason());
    } catch (const std::exception &error) {
        g_runtime.store(nullptr, std::memory_order_release);
        vcs::display_window_shutdown();
        vcs::shutdown_ge_gpu_backend();
        vcs::audio_output_shutdown();
        vcs::runtime_log_shutdown();
        g_game_running.store(false, std::memory_order_release);
        set_status(std::string(vcs::host_text("No se pudo iniciar el juego: ", "Could not start the game: ")) +
                   error.what());
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "%s", error.what());
    }
    g_game_started.store(false, std::memory_order_release);
}
} // namespace

void android_game_runtime_set_status(const char *status) {
    set_status(status != nullptr ? status : "");
}

void android_game_runtime_set_running() {
    g_game_running.store(true, std::memory_order_release);
}

extern "C" JNIEXPORT void JNICALL
Java_com_psprecomp_vcs_MainActivity_nativeSetLanguage(JNIEnv *env, jclass, jstring language) {
    vcs::set_host_language_english(java_string(env, language) != "es");
    std::lock_guard lock(g_state_mutex);
    if (g_status.empty())
        g_status = vcs::host_text("Listo. Esperando los datos del juego.",
                                  "Ready. Waiting for the game data.");
}

// Custom GPU driver for the next renderer start; an empty folder means the system driver.
extern "C" JNIEXPORT void JNICALL
Java_com_psprecomp_vcs_MainActivity_nativeSetGpuDriver(JNIEnv *env, jclass, jstring driver_dir,
        jstring library_name, jstring hook_dir) {
    vcs::set_vulkan_custom_driver(java_string(env, driver_dir), java_string(env, library_name),
                                  java_string(env, hook_dir));
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_psprecomp_vcs_MainActivity_nativeGpuDriverFailed(JNIEnv *, jclass) {
    return vcs::vulkan_custom_driver_failed() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_psprecomp_vcs_MainActivity_nativeGpuDeviceSummary(JNIEnv *env, jclass) {
    return env->NewStringUTF(vcs::vulkan_device_summary().c_str());
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_psprecomp_vcs_MainActivity_nativeGameRunning(JNIEnv *, jclass) {
    return g_game_running.load(std::memory_order_acquire) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_psprecomp_vcs_MainActivity_nativeStatus(JNIEnv *env, jclass) {
    std::lock_guard lock(g_state_mutex);
    return env->NewStringUTF(g_status.c_str());
}

extern "C" JNIEXPORT void JNICALL
Java_com_psprecomp_vcs_MainActivity_nativeSetSurface(JNIEnv *env, jclass, jobject surface) {
    ANativeWindow *window = surface != nullptr ? ANativeWindow_fromSurface(env, surface) : nullptr;
    // Read before display_window_set_surface can set a buffer geometry on it:
    // this is the panel size InternalResolutionMode=Desktop ("native") uses.
    if (window != nullptr)
        vcs::set_host_display_size(static_cast<std::uint32_t>(ANativeWindow_getWidth(window)),
                                   static_cast<std::uint32_t>(ANativeWindow_getHeight(window)));
    vcs::display_window_set_surface(window);
    if (window != nullptr) ANativeWindow_release(window);
}

extern "C" JNIEXPORT void JNICALL
Java_com_psprecomp_vcs_MainActivity_nativeSetDisplaySize(JNIEnv *, jclass, jint width, jint height) {
    if (width > 0 && height > 0)
        vcs::set_host_display_size(static_cast<std::uint32_t>(width),
                                   static_cast<std::uint32_t>(height));
}

extern "C" JNIEXPORT void JNICALL
Java_com_psprecomp_vcs_MainActivity_nativeSetInput(JNIEnv *, jclass, jint buttons,
        jint analog_x, jint analog_y, jboolean accelerate, jboolean brake) {
    vcs::HostInputState input{};
    input.buttons = static_cast<std::uint32_t>(buttons);
    input.analog_x = static_cast<std::uint8_t>(std::clamp(analog_x, 0, 255));
    input.analog_y = static_cast<std::uint8_t>(std::clamp(analog_y, 0, 255));
    input.accelerate = accelerate == JNI_TRUE;
    input.brake = brake == JNI_TRUE;
    vcs::display_window_set_input(input);
}

extern "C" JNIEXPORT void JNICALL
Java_com_psprecomp_vcs_MainActivity_nativeAddCameraMotion(JNIEnv *, jclass, jfloat dx, jfloat dy) {
    vcs::display_window_add_camera_motion(dx, dy);
}

extern "C" JNIEXPORT void JNICALL
Java_com_psprecomp_vcs_MainActivity_nativeSetCameraStick(JNIEnv *, jclass, jint x, jint y) {
    vcs::display_window_set_camera_stick(x, y);
}

extern "C" JNIEXPORT void JNICALL
Java_com_psprecomp_vcs_MainActivity_nativeStartGame(JNIEnv *env, jclass,
        jstring root, jstring app_data, jint image_fd, jstring decrypted_elf) {
    std::lock_guard lock(g_thread_mutex);
    if (g_game_started.exchange(true, std::memory_order_acq_rel)) return;
    g_stop_requested.store(false, std::memory_order_release);
    const std::string root_path = java_string(env, root);
    const std::string app_path = java_string(env, app_data);
    const std::string elf_path = decrypted_elf != nullptr ? java_string(env, decrypted_elf) : std::string{};
    const int fd = static_cast<int>(image_fd);
    if (g_game_thread.joinable()) g_game_thread.join();
    g_game_thread = std::thread([root_path, app_path, fd, elf_path] {
        run_game(root_path, app_path, fd, elf_path);
    });
}

extern "C" JNIEXPORT void JNICALL
Java_com_psprecomp_vcs_MainActivity_nativeApplyGraphicsSettings(JNIEnv *, jclass) {
    vcs::reload_vcs_image_options();
    vcs::ge_gpu_backend_request_image_options_reload();
}

extern "C" JNIEXPORT void JNICALL
Java_com_psprecomp_vcs_MainActivity_nativeSetPaused(JNIEnv *, jclass, jboolean paused) {
    vcs::set_game_paused(paused == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL
Java_com_psprecomp_vcs_MainActivity_nativeStopGame(JNIEnv *, jclass) {
    g_stop_requested.store(true, std::memory_order_release);
    if (psprecomp::Runtime *runtime = g_runtime.load(std::memory_order_acquire))
        runtime->request_stop();
    vcs::set_game_paused(false);  // wakes a paused game thread so it can stop
    std::lock_guard lock(g_thread_mutex);
    if (g_game_thread.joinable()) g_game_thread.join();
}

// Save states. Blocks until the game thread has done it at its next vblank,
// so Java calls it off the UI thread. Returns the message to show.
extern "C" JNIEXPORT jstring JNICALL
Java_com_psprecomp_vcs_MainActivity_nativeSaveState(JNIEnv *env, jclass, jboolean save,
                                                    jstring file) {
    std::string message;
    if (g_runtime.load(std::memory_order_acquire) == nullptr)
        message = vcs::host_text("El juego no está en marcha", "The game is not running");
    else
        (void)vcs::save_state_request(save == JNI_TRUE, java_string(env, file), message);
    return env->NewStringUTF(message.c_str());
}
