#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <fstream>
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
