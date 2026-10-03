#include <catch2/catch_test_macros.hpp>
#include <climits>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include "pareto_nbd/storage.hpp"

TEST_CASE("LocalDiskStorage round-trips a put through GetPath", "[storage]") {
    auto tmp_dir = std::filesystem::temp_directory_path() / "pareto_nbd_storage_test";
    std::filesystem::remove_all(tmp_dir);
    pareto_nbd::LocalDiskStorage storage(tmp_dir.string());

    REQUIRE_FALSE(storage.Exists("uploads/abc.csv"));
    storage.Put("uploads/abc.csv", "customer_id,transaction_date\nA,2024-01-01\n");
    REQUIRE(storage.Exists("uploads/abc.csv"));

    std::string path = storage.GetPath("uploads/abc.csv");
    {
        std::ifstream f(path);
        std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        REQUIRE(content == "customer_id,transaction_date\nA,2024-01-01\n");
    }  // f goes out of scope and closes here

    std::filesystem::remove_all(tmp_dir);
}

TEST_CASE("LocalDiskStorage creates nested directories as needed", "[storage]") {
    auto tmp_dir = std::filesystem::temp_directory_path() / "pareto_nbd_storage_test2";
    std::filesystem::remove_all(tmp_dir);
    pareto_nbd::LocalDiskStorage storage(tmp_dir.string());

    storage.Put("a/b/c/deep.csv", "x");
    REQUIRE(storage.Exists("a/b/c/deep.csv"));

    std::filesystem::remove_all(tmp_dir);
}

TEST_CASE("LocalDiskStorage::Remove deletes a stored key and ignores a missing one", "[storage]") {
    auto tmp_dir = std::filesystem::temp_directory_path() / "pareto_nbd_storage_test3";
    std::filesystem::remove_all(tmp_dir);
    pareto_nbd::LocalDiskStorage storage(tmp_dir.string());

    storage.Put("mcmc/job_fit.json", "{}");
    REQUIRE(storage.Exists("mcmc/job_fit.json"));
    storage.Remove("mcmc/job_fit.json");
    REQUIRE_FALSE(storage.Exists("mcmc/job_fit.json"));

    REQUIRE_NOTHROW(storage.Remove("never/written.csv"));
    REQUIRE_NOTHROW(storage.Remove("mcmc/job_fit.json"));

    std::filesystem::remove_all(tmp_dir);
}

TEST_CASE("LocalDiskStorage::Remove cannot escape the storage root", "[storage]") {
    auto base = std::filesystem::temp_directory_path() / "pareto_nbd_storage_test4";
    std::filesystem::remove_all(base);
    auto root = base / "root";
    pareto_nbd::LocalDiskStorage storage(root.string());
    {
        std::ofstream f(base / "outside.txt");
        f << "keep";
    }
    storage.Remove("../outside.txt");
    storage.Remove((base / "outside.txt").string());
    REQUIRE(std::filesystem::exists(base / "outside.txt"));

    std::filesystem::remove_all(base);
}

// ---- Hardening Task 1: centralised key validation, atomic Put, ResolveUploadDir ----

namespace {

void SetEnv(const char* k, const std::string& v) {
#ifdef _WIN32
    _putenv_s(k, v.c_str());
#else
    setenv(k, v.c_str(), 1);
#endif
}
void UnsetEnv(const char* k) {
#ifdef _WIN32
    _putenv_s(k, "");
#else
    unsetenv(k);
#endif
}

size_t CountFiles(const std::filesystem::path& dir) {
    size_t n = 0;
    for (const auto& e : std::filesystem::recursive_directory_iterator(dir)) {
        if (e.is_regular_file()) ++n;
    }
    return n;
}

// Removes `dir` (and its parent, when that was created too) on scope exit, but only if the test
// is what created it: a pre-existing directory (e.g. a dev api_server's ./data/uploads) is kept.
class RemoveIfCreated {
public:
    explicit RemoveIfCreated(std::filesystem::path dir)
        : dir_(std::move(dir)),
          dir_existed_(std::filesystem::exists(dir_)),
          parent_existed_(std::filesystem::exists(dir_.parent_path())) {}
    ~RemoveIfCreated() {
        std::error_code ec;
        if (!dir_existed_) std::filesystem::remove_all(dir_, ec);
        if (!parent_existed_ && std::filesystem::is_empty(dir_.parent_path(), ec)) {
            std::filesystem::remove(dir_.parent_path(), ec);
        }
    }
    RemoveIfCreated(const RemoveIfCreated&) = delete;
    RemoveIfCreated& operator=(const RemoveIfCreated&) = delete;

private:
    std::filesystem::path dir_;
    bool dir_existed_, parent_existed_;
};

}  // namespace

TEST_CASE("LocalDiskStorage rejects empty, absolute and parent-escaping keys", "[storage][keys]") {
    auto base = std::filesystem::temp_directory_path() / "pareto_nbd_storage_keys";
    std::filesystem::remove_all(base);
    auto root = base / "root";
    pareto_nbd::LocalDiskStorage storage(root.string());

    REQUIRE_THROWS_AS(storage.Put("../x", "bad"), std::invalid_argument);
    REQUIRE_THROWS_AS(storage.Put("a/../../x", "bad"), std::invalid_argument);
    REQUIRE_THROWS_AS(storage.Put("/abs", "bad"), std::invalid_argument);
    REQUIRE_THROWS_AS(storage.Put("", "bad"), std::invalid_argument);
    REQUIRE_THROWS_AS(storage.GetPath(""), std::invalid_argument);
    REQUIRE_THROWS_AS(storage.GetPath("../x"), std::invalid_argument);
    REQUIRE_FALSE(storage.Exists(""));
    REQUIRE_FALSE(storage.Exists("../root"));
    REQUIRE_FALSE(std::filesystem::exists(base / "x"));

    std::filesystem::remove_all(base);
}

TEST_CASE("LocalDiskStorage::Remove ignores empty keys and never removes a directory",
          "[storage][keys]") {
    auto base = std::filesystem::temp_directory_path() / "pareto_nbd_storage_keys2";
    std::filesystem::remove_all(base);
    pareto_nbd::LocalDiskStorage storage(base.string());
    storage.Put("mcmc/job.json", "{}");
    // Empty directories are what std::filesystem::remove would actually delete.
    std::filesystem::create_directories(base / "emptydir");

    REQUIRE_NOTHROW(storage.Remove("emptydir"));
    REQUIRE(std::filesystem::is_directory(base / "emptydir"));
    REQUIRE_NOTHROW(storage.Remove(""));
    REQUIRE_NOTHROW(storage.Remove("mcmc"));
    storage.Remove("mcmc/job.json");
    REQUIRE_NOTHROW(storage.Remove("mcmc"));  // now an EMPTY dir: still must survive
    REQUIRE(std::filesystem::is_directory(base / "mcmc"));
    storage.Put("mcmc/job.json", "{}");
    REQUIRE(std::filesystem::exists(base));
    REQUIRE(std::filesystem::is_directory(base / "mcmc"));
    REQUIRE(storage.Exists("mcmc/job.json"));

    std::filesystem::remove_all(base);
}

TEST_CASE("LocalDiskStorage::Put throws on an unwritable target and leaves nothing behind",
          "[storage][atomic]") {
    auto base = std::filesystem::temp_directory_path() / "pareto_nbd_storage_atomic";
    std::filesystem::remove_all(base);
    pareto_nbd::LocalDiskStorage storage(base.string());
    storage.Put("blocker", "i am a regular file");

    // A path component that is an existing regular file: the parent directory cannot exist.
    REQUIRE_THROWS(storage.Put("blocker/x.csv", "data"));
    REQUIRE_FALSE(storage.Exists("blocker/x.csv"));

    // Target is an existing directory: the final rename must fail, throw, and drop the temp.
    storage.Put("dir/inner.csv", "x");
    REQUIRE_THROWS_AS(storage.Put("dir", "data"), std::runtime_error);
    REQUIRE(std::filesystem::is_directory(base / "dir"));
    REQUIRE(CountFiles(base) == 2);  // blocker + dir/inner.csv, no stray temp file

    std::filesystem::remove_all(base);
}

TEST_CASE("LocalDiskStorage::Put replaces an existing file atomically and leaves no temp file",
          "[storage][atomic]") {
    auto base = std::filesystem::temp_directory_path() / "pareto_nbd_storage_atomic2";
    std::filesystem::remove_all(base);
    pareto_nbd::LocalDiskStorage storage(base.string());
    storage.Put("uploads/a.csv", "first");
    storage.Put("uploads/a.csv", "second");
    std::string content;
    {
        std::ifstream f(storage.GetPath("uploads/a.csv"));
        content.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    }
    REQUIRE(content == "second");
    REQUIRE(CountFiles(base) == 1);
    std::filesystem::remove_all(base);
}

TEST_CASE("ResolveUploadDir defaults, honours PARETO_UPLOAD_DIR and rejects unwritable dirs",
          "[storage][uploaddir]") {
    UnsetEnv("PARETO_UPLOAD_DIR");
    const RemoveIfCreated default_dir_guard(std::filesystem::absolute("./data/uploads"));
    auto dflt = std::filesystem::path(pareto_nbd::ResolveUploadDir());
    REQUIRE(dflt.is_absolute());
    REQUIRE(dflt == (std::filesystem::absolute("./data/uploads")).lexically_normal());
    REQUIRE(std::filesystem::is_directory(dflt));

    auto base = std::filesystem::temp_directory_path() / "pareto_nbd_uploaddir_test";
    std::filesystem::remove_all(base);
    SetEnv("PARETO_UPLOAD_DIR", (base / "nested" / "up").string());
    auto resolved = std::filesystem::path(pareto_nbd::ResolveUploadDir());
    REQUIRE(resolved.is_absolute());
    REQUIRE(std::filesystem::is_directory(base / "nested" / "up"));

    // Relative env values become absolute.
    SetEnv("PARETO_UPLOAD_DIR", "rel_uploaddir_probe");
    auto rel = std::filesystem::path(pareto_nbd::ResolveUploadDir());
    REQUIRE(rel.is_absolute());
    std::filesystem::remove_all(rel);

    // A path whose component is a regular file can never be a writable directory.
    {
        std::ofstream f(base / "file.txt");
        f << "x";
    }
    SetEnv("PARETO_UPLOAD_DIR", (base / "file.txt").string());
    REQUIRE_THROWS_AS(pareto_nbd::ResolveUploadDir(), std::runtime_error);
    SetEnv("PARETO_UPLOAD_DIR", (base / "file.txt" / "sub").string());
    REQUIRE_THROWS_AS(pareto_nbd::ResolveUploadDir(), std::runtime_error);

    UnsetEnv("PARETO_UPLOAD_DIR");
    std::filesystem::remove_all(base);
}

TEST_CASE("LocalDiskStorage rejects only a whole '..' component, not '..' inside a name",
          "[storage][keys]") {
    auto base = std::filesystem::temp_directory_path() / "pareto_nbd_storage_dotdot";
    std::filesystem::remove_all(base);
    pareto_nbd::LocalDiskStorage storage(base.string());
    REQUIRE_NOTHROW(storage.Put("uploads/a..b.csv", "x"));
    REQUIRE(storage.Exists("uploads/a..b.csv"));
    REQUIRE(std::filesystem::exists(base / "uploads" / "a..b.csv"));
    REQUIRE_NOTHROW(storage.Put("uploads/..hidden", "y"));
    REQUIRE(storage.Exists("uploads/..hidden"));
    REQUIRE_THROWS_AS(storage.Put("uploads/../a.csv", "z"), std::invalid_argument);
    std::filesystem::remove_all(base);
}

TEST_CASE("LocalDiskStorage::Put leaves no temp file and ResolveUploadDir no probe file",
          "[storage][atomic]") {
    auto base = std::filesystem::temp_directory_path() / "pareto_nbd_storage_tmpnames";
    std::filesystem::remove_all(base);
    {
        pareto_nbd::LocalDiskStorage storage(base.string());
        for (int i = 0; i < 20; ++i) storage.Put("uploads/same.csv", std::to_string(i));
        REQUIRE(CountFiles(base) == 1);
    }
    SetEnv("PARETO_UPLOAD_DIR", (base / "probe").string());
    pareto_nbd::ResolveUploadDir();
    UnsetEnv("PARETO_UPLOAD_DIR");
    REQUIRE(std::filesystem::is_empty(base / "probe"));
    std::filesystem::remove_all(base);
}
