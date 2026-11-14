#pragma once

// The game's files read straight from the user's disc image (ISO or CSO),
// without unpacking it first.
//
// The image is mounted at a host directory -- the game root -- and every host
// path under it resolves inside the image instead of on disk. The HLE file
// layer (vcs_profile.cpp) and the media decoders ask here first and fall back
// to the real file system for anything outside the mount (saves, settings) or
// when no image is mounted (an unpacked PSP_GAME folder).

#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace vcs::game_fs {

struct Entry {
    std::string name;           // as on the disc
    bool directory{};
    std::uint64_t size{};
    std::uint64_t offset{};     // byte offset of the data in the image
};

// Takes over `fd`, an open, seekable ISO or CSO, and mounts it at `root`.
bool mount_image(int fd, const std::filesystem::path &root, std::string &error);
[[nodiscard]] bool mounted() noexcept;

// The game root of this run, mounted or not. Save states made under another
// root (an older install, an unpacked folder) are remapped onto it.
void set_game_root(const std::filesystem::path &root);
[[nodiscard]] const std::filesystem::path &game_root() noexcept;
// A path under some ".../PSP_GAME/..." moved under the current root.
[[nodiscard]] std::filesystem::path remap_to_game_root(const std::filesystem::path &path);

// True when `path` lies under the mounted image's root (whether or not the
// image has it): the caller must not look on disk for it.
[[nodiscard]] bool inside(const std::filesystem::path &path);
// The entry for `path` (case-insensitive, as the PSP's UMD file system is).
[[nodiscard]] std::optional<Entry> stat(const std::filesystem::path &path);
bool list(const std::filesystem::path &directory, std::vector<Entry> &entries);

// Reads from a file of the image; returns the bytes read (short at its end).
std::size_t read(const Entry &file, std::uint64_t offset, std::span<std::uint8_t> output);
bool read_file(const std::filesystem::path &path, std::vector<std::uint8_t> &bytes);
// A read-only stream over one file of the image (for the guest's file handles).
[[nodiscard]] std::unique_ptr<std::iostream> open_stream(const Entry &file);

// Host time spent reading the image and the slowest single read since the
// last call, for the performance log.
struct ReadStats {
    std::uint64_t reads{};
    std::uint64_t bytes{};
    std::uint64_t total_ns{};
    std::uint64_t max_ns{};
};
ReadStats take_read_stats();

} // namespace vcs::game_fs
