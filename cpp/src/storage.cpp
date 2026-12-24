#include "pareto_nbd/storage.hpp"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace pareto_nbd {

namespace {

namespace fs = std::filesystem;

std::string ProcessId() {
#ifdef _WIN32
    return std::to_string(_getpid());
#else
    return std::to_string(getpid());
#endif
}

// A suffix no other writer of the same directory can produce: the process id (api_server and
// worker share the upload root), a random per-process tag (a recycled pid), and a per-process
// counter (concurrent requests in one process).
std::string UniqueSuffix() {
    static const std::string process_tag = [] {
        std::random_device rd;
        const uint64_t r = (static_cast<uint64_t>(rd()) << 32) ^ rd();
        return ProcessId() + "." + std::to_string(r);
    }();
    static std::atomic<unsigned long long> counter{0};
    return process_tag + "." + std::to_string(counter.fetch_add(1));
}

// The single place a storage key becomes a path. Returns the key as a relative path, or
// nullopt for a key that must never touch the disk: empty, absolute (drive/root), containing a
// ".." component (escapes the root), or naming no file (only "." components, or a trailing
// separator). Every public method goes through this, so the rules cannot drift between them.
bool ValidateKey(const std::string& key, fs::path& rel_out) {
    if (key.empty()) return false;
    const fs::path rel(key);
    if (rel.is_absolute() || rel.has_root_name() || rel.has_root_directory()) return false;
    bool has_name = false;
    for (const auto& part : rel) {
        if (part == "..") return false;
        if (part.empty() || part == ".") continue;
        has_name = true;
    }
    if (!has_name || !rel.has_filename() || rel.filename() == "." ) return false;
    rel_out = rel;
    return true;
}

fs::path RequirePath(const std::string& root, const std::string& key) {
    fs::path rel;
    if (!ValidateKey(key, rel)) {
        throw std::invalid_argument("invalid storage key: '" + key + "'");
    }
    return fs::path(root) / rel;
}

}  // namespace

LocalDiskStorage::LocalDiskStorage(std::string root_dir) : root_dir_(std::move(root_dir)) {
    std::filesystem::create_directories(root_dir_);
}

std::string LocalDiskStorage::GetPath(const std::string& key) {
    return RequirePath(root_dir_, key).string();
}

bool LocalDiskStorage::Exists(const std::string& key) {
    fs::path rel;
    if (!ValidateKey(key, rel)) return false;
    std::error_code ec;
    return fs::exists(fs::path(root_dir_) / rel, ec);
}

void LocalDiskStorage::Put(const std::string& key, std::string_view bytes) {
    const fs::path target = RequirePath(root_dir_, key);
    fs::create_directories(target.parent_path());

    // Write to a sibling temp name, check the stream, then rename into place: a reader (the
    // worker) never sees a half-written file, and a full disk (ENOSPC/EIO) surfaces as an
    // exception instead of a silently truncated upload.
    const fs::path tmp =
        target.parent_path() / (target.filename().string() + ".tmp." + UniqueSuffix());
    auto discard_tmp = [&] {
        std::error_code ec;
        fs::remove(tmp, ec);
    };
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) throw std::runtime_error("could not open '" + tmp.string() + "' for writing");
        f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        f.flush();
        f.close();
        if (f.fail()) {
            f.clear();
            discard_tmp();
            throw std::runtime_error("failed writing '" + tmp.string() + "' (disk full?)");
        }
    }
    std::error_code ec;
    fs::rename(tmp, target, ec);
    if (ec) {
        discard_tmp();
        throw std::runtime_error("could not move '" + tmp.string() + "' into place at '" +
                                 target.string() + "': " + ec.message());
    }
}

void LocalDiskStorage::Remove(const std::string& key) {
    // Destructive, so the invalid-key rules apply here too, and a key that resolves to a
    // directory is never removed (std::filesystem::remove deletes empty directories, and an
    // empty key would resolve to the storage root itself).
    fs::path rel;
    if (!ValidateKey(key, rel)) return;
    const fs::path target = fs::path(root_dir_) / rel;
    std::error_code ec;
    if (fs::is_directory(target, ec)) return;
    fs::remove(target, ec);
}

std::string ResolveUploadDir() {
    const char* env = std::getenv("PARETO_UPLOAD_DIR");
    const std::string raw = (env != nullptr && *env != '\0') ? env : "./data/uploads";
    std::error_code ec;
    const fs::path dir = fs::absolute(fs::path(raw), ec).lexically_normal();
    if (ec) throw std::runtime_error("cannot resolve upload directory '" + raw + "': " + ec.message());
    fs::create_directories(dir, ec);
    if (ec || !fs::is_directory(dir)) {
        throw std::runtime_error("upload directory '" + dir.string() +
                                 "' is not a usable directory (set PARETO_UPLOAD_DIR)" +
                                 (ec ? ": " + ec.message() : std::string()));
    }
    // Writability probe: create and delete a file, named per process so an api_server and a
    // worker starting together never delete each other's probe.
    const fs::path probe = dir / (".pareto_write_probe." + UniqueSuffix());
    {
        std::ofstream f(probe, std::ios::binary | std::ios::trunc);
        f << "x";
        f.flush();
        if (!f) {
            throw std::runtime_error("upload directory '" + dir.string() +
                                     "' is not writable (set PARETO_UPLOAD_DIR)");
        }
    }
    fs::remove(probe, ec);
    return dir.string();
}

}  // namespace pareto_nbd
