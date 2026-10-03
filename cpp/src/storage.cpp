#include "pareto_nbd/storage.hpp"

#include <filesystem>
#include <fstream>

namespace pareto_nbd {

LocalDiskStorage::LocalDiskStorage(std::string root_dir) : root_dir_(std::move(root_dir)) {
    std::filesystem::create_directories(root_dir_);
}

std::string LocalDiskStorage::GetPath(const std::string& key) {
    return (std::filesystem::path(root_dir_) / key).string();
}

bool LocalDiskStorage::Exists(const std::string& key) {
    return std::filesystem::exists(GetPath(key));
}

void LocalDiskStorage::Put(const std::string& key, const std::string& bytes) {
    auto path = std::filesystem::path(GetPath(key));
    std::filesystem::create_directories(path.parent_path());
    std::ofstream f(path, std::ios::binary);
    f << bytes;
}

void LocalDiskStorage::Remove(const std::string& key) {
    // Unlike Put/Exists, Remove is destructive, so refuse any key that could resolve outside
    // root_dir_ (absolute paths, or a ".." component) instead of trusting the caller.
    const std::filesystem::path rel(key);
    if (rel.is_absolute() || rel.has_root_name() || rel.has_root_directory()) return;
    for (const auto& part : rel) {
        if (part == "..") return;
    }
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path(root_dir_) / rel, ec);
}

}  // namespace pareto_nbd
