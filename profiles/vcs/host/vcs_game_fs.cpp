#include "vcs_game_fs.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstring>
#include <istream>
#include <list>
#include <mutex>
#include <streambuf>
#include <unordered_map>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif
#if defined(VCS_HAVE_ZLIB)
#include <zlib.h>
#endif

namespace vcs::game_fs {
namespace {

constexpr std::uint64_t kSector = 2048u;

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

std::uint32_t le32(const std::uint8_t *p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8u) |
           (static_cast<std::uint32_t>(p[2]) << 16u) | (static_cast<std::uint32_t>(p[3]) << 24u);
}

// The image as a flat run of bytes: a plain ISO read with pread, or a CSO
// (CISO v1: deflated blocks behind an offset table) decompressed on demand.
class Image {
public:
    ~Image() {
#if !defined(_WIN32)
        if (fd_ >= 0) ::close(fd_);
#endif
    }

    bool open(int fd, std::string &error) {
#if defined(_WIN32)
        (void)fd;
        error = "disc images are not supported on this platform";
        return false;
#else
        fd_ = fd;
        struct stat info{};
        if (::fstat(fd_, &info) != 0) { error = "cannot read the image's size"; return false; }
        file_size_ = static_cast<std::uint64_t>(info.st_size);
        std::array<std::uint8_t, 24> header{};
        if (!pread_all(0u, header.data(), header.size())) { error = "cannot read the image"; return false; }
        if (std::memcmp(header.data(), "CISO", 4u) != 0) {
            size_ = file_size_;
            return true;
        }
#if defined(VCS_HAVE_ZLIB)
        const std::uint32_t header_size = le32(header.data() + 4u);
        std::uint64_t total = 0u;
        std::memcpy(&total, header.data() + 8u, sizeof(total));
        block_size_ = le32(header.data() + 16u);
        align_ = header[21];
        if (block_size_ == 0u || block_size_ > (1u << 20u) || total == 0u) {
            error = "unsupported CSO file";
            return false;
        }
        const std::uint64_t blocks = (total + block_size_ - 1u) / block_size_;
        std::vector<std::uint8_t> table(static_cast<std::size_t>((blocks + 1u) * 4u));
        if (!pread_all(std::max<std::uint64_t>(24u, header_size), table.data(), table.size())) {
            error = "cannot read the CSO block table";
            return false;
        }
        index_.resize(static_cast<std::size_t>(blocks + 1u));
        for (std::size_t i = 0; i < index_.size(); ++i) index_[i] = le32(table.data() + 4u * i);
        size_ = total;
        cso_ = true;
        return true;
#else
        error = "CSO images are not supported in this build";
        return false;
#endif
#endif
    }

    [[nodiscard]] std::uint64_t size() const noexcept { return size_; }

    // Thread-safe: the guest's file reads and the media decoders share it.
    std::size_t read(std::uint64_t offset, std::uint8_t *output, std::size_t length) {
        if (offset >= size_) return 0u;
        length = static_cast<std::size_t>(std::min<std::uint64_t>(length, size_ - offset));
        const auto start = std::chrono::steady_clock::now();
        std::size_t done = 0u;
        {
            std::lock_guard lock(mutex_);
            done = cso_ ? read_cso(offset, output, length)
                        : (pread_all(offset, output, length) ? length : 0u);
            const auto elapsed = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - start).count());
            ++stats_.reads;
            stats_.bytes += done;
            stats_.total_ns += elapsed;
            stats_.max_ns = std::max(stats_.max_ns, elapsed);
        }
        return done;
    }

    ReadStats take_stats() {
        std::lock_guard lock(mutex_);
        const ReadStats out = stats_;
        stats_ = {};
        return out;
    }

private:
    bool pread_all(std::uint64_t offset, std::uint8_t *output, std::size_t length) {
#if defined(_WIN32)
        (void)offset; (void)output; (void)length;
        return false;
#else
        while (length > 0u) {
            const ssize_t n = ::pread(fd_, output, length, static_cast<off_t>(offset));
            if (n <= 0) return false;
            output += n;
            offset += static_cast<std::uint64_t>(n);
            length -= static_cast<std::size_t>(n);
        }
        return true;
#endif
    }

#if defined(VCS_HAVE_ZLIB)
    // Decompressed blocks kept for the next reads: the game reads a file in
    // chunks smaller than a CSO block.
    const std::vector<std::uint8_t> *block(std::uint64_t number) {
        for (auto it = cache_.begin(); it != cache_.end(); ++it) {
            if (it->first != number) continue;
            cache_.splice(cache_.begin(), cache_, it);
            return &cache_.front().second;
        }
        const std::uint32_t raw_start = index_[static_cast<std::size_t>(number)];
        const std::uint32_t raw_end = index_[static_cast<std::size_t>(number) + 1u];
        const std::uint64_t start = static_cast<std::uint64_t>(raw_start & 0x7FFFFFFFu) << align_;
        const std::uint64_t end = static_cast<std::uint64_t>(raw_end & 0x7FFFFFFFu) << align_;
        if (end <= start) return nullptr;
        const std::size_t stored = static_cast<std::size_t>(
            std::min<std::uint64_t>(end - start, block_size_ + 1024u));
        compressed_.resize(stored);
        // The last block may end before its index entry's padding.
        const std::size_t readable = static_cast<std::size_t>(
            std::min<std::uint64_t>(stored, file_size_ > start ? file_size_ - start : 0u));
        if (readable == 0u || !pread_all(start, compressed_.data(), readable)) return nullptr;
        std::vector<std::uint8_t> data(block_size_);
        if ((raw_start & 0x80000000u) != 0u) {
            std::memcpy(data.data(), compressed_.data(), std::min<std::size_t>(readable, block_size_));
        } else {
            z_stream z{};
            if (inflateInit2(&z, -15) != Z_OK) return nullptr;
            z.next_in = compressed_.data();
            z.avail_in = static_cast<uInt>(readable);
            z.next_out = data.data();
            z.avail_out = static_cast<uInt>(data.size());
            const int result = inflate(&z, Z_FINISH);
            inflateEnd(&z);
            if (result != Z_STREAM_END && result != Z_OK && result != Z_BUF_ERROR) return nullptr;
        }
        cache_.emplace_front(number, std::move(data));
        if (cache_.size() > kCachedBlocks) cache_.pop_back();
        return &cache_.front().second;
    }

    std::size_t read_cso(std::uint64_t offset, std::uint8_t *output, std::size_t length) {
        std::size_t done = 0u;
        while (done < length) {
            const std::uint64_t position = offset + done;
            const std::uint64_t number = position / block_size_;
            if (number + 1u >= index_.size()) break;
            const std::vector<std::uint8_t> *data = block(number);
            if (data == nullptr) break;
            const std::size_t within = static_cast<std::size_t>(position % block_size_);
            const std::size_t n = std::min<std::size_t>(block_size_ - within, length - done);
            std::memcpy(output + done, data->data() + within, n);
            done += n;
        }
        return done;
    }

    static constexpr std::size_t kCachedBlocks = 64u;
    std::vector<std::uint32_t> index_;
    std::uint32_t block_size_{};
    std::uint32_t align_{};
    std::vector<std::uint8_t> compressed_;
    std::list<std::pair<std::uint64_t, std::vector<std::uint8_t>>> cache_;
#else
    std::size_t read_cso(std::uint64_t, std::uint8_t *, std::size_t) { return 0u; }
#endif

    int fd_{-1};
    bool cso_{};
    std::uint64_t file_size_{};
    std::uint64_t size_{};
    std::mutex mutex_;
    ReadStats stats_{};
};

// The mounted image and its ISO 9660 tree, keyed by lower-case path relative
// to the root ("" is the root, "psp_game/usrdir" a directory).
struct Mount {
    std::unique_ptr<Image> image;
    std::string root;   // generic string of the mount root, no trailing '/'
    std::unordered_map<std::string, Entry> entries;
    std::unordered_map<std::string, std::vector<Entry>> directories;
};

Mount &mount() {
    static Mount instance;
    return instance;
}

std::filesystem::path &current_root() {
    static std::filesystem::path root;
    return root;
}

bool walk(Image &image, const Entry &directory, const std::string &key, Mount &out, int depth) {
    if (depth > 16 || directory.size > (16u << 20u)) return false;
    std::vector<std::uint8_t> data(static_cast<std::size_t>(directory.size));
    if (image.read(directory.offset, data.data(), data.size()) != data.size()) return false;
    std::vector<Entry> &children = out.directories[key];
    std::size_t at = 0u;
    while (at < data.size()) {
        const std::size_t length = data[at];
        if (length == 0u) {
            at = (at / kSector + 1u) * kSector;  // records never cross a sector
            continue;
        }
        if (at + 33u > data.size() || at + length > data.size()) break;
        const std::size_t name_length = data[at + 32u];
        const bool special = name_length == 1u && (data[at + 33u] == 0u || data[at + 33u] == 1u);
        if (!special && at + 33u + name_length <= data.size()) {
            std::string name(reinterpret_cast<const char *>(data.data() + at + 33u), name_length);
            if (const auto semicolon = name.find(';'); semicolon != std::string::npos) name.resize(semicolon);
            if (!name.empty() && name.back() == '.') name.pop_back();
            Entry entry;
            entry.name = name;
            entry.directory = (data[at + 25u] & 2u) != 0u;
            entry.size = le32(data.data() + at + 10u);
            entry.offset = static_cast<std::uint64_t>(le32(data.data() + at + 2u)) * kSector;
            const std::string child_key = key.empty() ? lower(name) : key + "/" + lower(name);
            children.push_back(entry);
            out.entries[child_key] = entry;
            if (entry.directory && !walk(image, entry, child_key, out, depth + 1)) return false;
        }
        at += length;
    }
    std::sort(children.begin(), children.end(),
              [](const Entry &a, const Entry &b) { return a.name < b.name; });
    return true;
}

// The key for `path` under the mount, or nullopt when it is outside it.
std::optional<std::string> key_for(const std::filesystem::path &path) {
    const Mount &m = mount();
    if (m.image == nullptr) return std::nullopt;
    const std::string text = path.lexically_normal().generic_string();
    if (text.size() < m.root.size() || text.compare(0, m.root.size(), m.root) != 0) return std::nullopt;
    if (text.size() == m.root.size()) return std::string{};
    if (text[m.root.size()] != '/') return std::nullopt;
    std::string relative = lower(text.substr(m.root.size() + 1u));
    while (!relative.empty() && relative.back() == '/') relative.pop_back();
    // Only what the disc has at its top (PSP_GAME, UMD_DATA.BIN): memory-stick
    // paths share the game root and stay on disk, where they can be written.
    const std::string top = relative.substr(0u, relative.find('/'));
    if (!top.empty() && m.entries.find(top) == m.entries.end()) return std::nullopt;
    return relative;
}

// A read-only streambuf over one file of the image, buffered for the small
// sequential reads games make, and passing large reads straight through.
class ImageStreambuf : public std::streambuf {
public:
    explicit ImageStreambuf(Entry file) : file_(std::move(file)) {}

protected:
    int_type underflow() override {
        if (gptr() != nullptr && gptr() < egptr()) return traits_type::to_int_type(*gptr());
        const std::uint64_t position = buffer_start_ + static_cast<std::uint64_t>(egptr() - eback());
        return fill(position) ? traits_type::to_int_type(*gptr()) : traits_type::eof();
    }

    std::streamsize xsgetn(char *output, std::streamsize count) override {
        std::streamsize done = 0;
        // What the buffer still holds first.
        const std::streamsize buffered = egptr() - gptr();
        if (buffered > 0) {
            const std::streamsize n = std::min(buffered, count);
            std::memcpy(output, gptr(), static_cast<std::size_t>(n));
            gbump(static_cast<int>(n));
            done = n;
        }
        if (done == count) return done;
        const std::uint64_t position = current();
        const std::size_t want = static_cast<std::size_t>(count - done);
        if (want >= buffer_.size()) {
            const std::size_t got = game_fs::read(
                file_, position, std::span<std::uint8_t>(reinterpret_cast<std::uint8_t *>(output + done), want));
            set_empty(position + got);
            return done + static_cast<std::streamsize>(got);
        }
        if (!fill(position)) return done;
        const std::streamsize n = std::min<std::streamsize>(egptr() - gptr(), count - done);
        std::memcpy(output + done, gptr(), static_cast<std::size_t>(n));
        gbump(static_cast<int>(n));
        return done + n;
    }

    pos_type seekoff(off_type offset, std::ios_base::seekdir direction, std::ios_base::openmode) override {
        std::int64_t base = 0;
        if (direction == std::ios_base::cur) base = static_cast<std::int64_t>(current());
        else if (direction == std::ios_base::end) base = static_cast<std::int64_t>(file_.size);
        const std::int64_t target = base + static_cast<std::int64_t>(offset);
        if (target < 0) return pos_type(off_type(-1));
        return seekpos(pos_type(off_type(target)), std::ios_base::in);
    }

    pos_type seekpos(pos_type position, std::ios_base::openmode) override {
        const auto target = static_cast<std::uint64_t>(static_cast<off_type>(position));
        // Inside the buffer: just move the get pointer.
        if (eback() != nullptr && target >= buffer_start_ &&
            target <= buffer_start_ + static_cast<std::uint64_t>(egptr() - eback())) {
            setg(eback(), eback() + (target - buffer_start_), egptr());
        } else {
            set_empty(target);
        }
        return position;
    }

    std::streamsize showmanyc() override {
        const std::uint64_t position = current();
        return position < file_.size ? static_cast<std::streamsize>(file_.size - position) : -1;
    }

private:
    std::uint64_t current() const {
        return eback() == nullptr ? buffer_start_
                                  : buffer_start_ + static_cast<std::uint64_t>(gptr() - eback());
    }
    void set_empty(std::uint64_t position) {
        buffer_start_ = position;
        char *base = reinterpret_cast<char *>(buffer_.data());
        setg(base, base, base);
    }
    bool fill(std::uint64_t position) {
        const std::size_t got = game_fs::read(file_, position, std::span<std::uint8_t>(buffer_));
        buffer_start_ = position;
        char *base = reinterpret_cast<char *>(buffer_.data());
        setg(base, base, base + got);
        return got > 0u;
    }

    Entry file_;
    std::array<std::uint8_t, 64u * 1024u> buffer_{};
    std::uint64_t buffer_start_{};
};

class ImageStream : public std::iostream {
public:
    explicit ImageStream(const Entry &file) : std::iostream(nullptr), buffer_(file) { rdbuf(&buffer_); }

private:
    ImageStreambuf buffer_;
};

} // namespace

bool mount_image(int fd, const std::filesystem::path &root, std::string &error) {
    auto image = std::make_unique<Image>();
    if (!image->open(fd, error)) return false;
    std::array<std::uint8_t, kSector> volume{};
    if (image->read(16u * kSector, volume.data(), volume.size()) != volume.size() ||
        volume[0] != 1u || std::memcmp(volume.data() + 1u, "CD001", 5u) != 0) {
        error = "not an ISO 9660 disc image";
        return false;
    }
    Mount fresh;
    Entry root_entry;
    root_entry.directory = true;
    root_entry.size = le32(volume.data() + 156u + 10u);
    root_entry.offset = static_cast<std::uint64_t>(le32(volume.data() + 156u + 2u)) * kSector;
    fresh.entries[""] = root_entry;
    if (!walk(*image, root_entry, "", fresh, 0)) {
        error = "the image's directory tree is damaged";
        return false;
    }
    fresh.root = root.lexically_normal().generic_string();
    while (fresh.root.size() > 1u && fresh.root.back() == '/') fresh.root.pop_back();
    fresh.image = std::move(image);
    mount() = std::move(fresh);
    set_game_root(root);
    return true;
}

bool mounted() noexcept { return mount().image != nullptr; }

void set_game_root(const std::filesystem::path &root) { current_root() = root.lexically_normal(); }
const std::filesystem::path &game_root() noexcept { return current_root(); }

std::filesystem::path remap_to_game_root(const std::filesystem::path &path) {
    if (current_root().empty()) return path;
    const std::string text = path.generic_string();
    const auto marker = text.rfind("/PSP_GAME/");
    if (marker == std::string::npos) return path;
    return current_root() / text.substr(marker + 1u);
}

bool inside(const std::filesystem::path &path) { return key_for(path).has_value(); }

std::optional<Entry> stat(const std::filesystem::path &path) {
    const auto key = key_for(path);
    if (!key) return std::nullopt;
    const auto found = mount().entries.find(*key);
    if (found == mount().entries.end()) return std::nullopt;
    return found->second;
}

bool list(const std::filesystem::path &directory, std::vector<Entry> &entries) {
    const auto key = key_for(directory);
    if (!key) return false;
    const auto found = mount().directories.find(*key);
    if (found == mount().directories.end()) return false;
    entries = found->second;
    return true;
}

std::size_t read(const Entry &file, std::uint64_t offset, std::span<std::uint8_t> output) {
    Image *image = mount().image.get();
    if (image == nullptr || file.directory || offset >= file.size || output.empty()) return 0u;
    const std::size_t length = static_cast<std::size_t>(std::min<std::uint64_t>(output.size(), file.size - offset));
    return image->read(file.offset + offset, output.data(), length);
}

bool read_file(const std::filesystem::path &path, std::vector<std::uint8_t> &bytes) {
    const auto entry = stat(path);
    if (!entry || entry->directory) return false;
    bytes.resize(static_cast<std::size_t>(entry->size));
    return read(*entry, 0u, bytes) == bytes.size();
}

std::unique_ptr<std::iostream> open_stream(const Entry &file) {
    if (file.directory) return nullptr;
    return std::make_unique<ImageStream>(file);
}

ReadStats take_read_stats() {
    Image *image = mount().image.get();
    return image != nullptr ? image->take_stats() : ReadStats{};
}

} // namespace vcs::game_fs
