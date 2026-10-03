#pragma once
#include <string>
#include <string_view>

namespace pareto_nbd {

// Where uploaded CSVs and generated exports live. Every caller (the upload endpoint, the
// worker, the export endpoint) goes through this interface, never a filesystem or S3 API
// directly -- swapping LocalDiskStorage for a MinIO-backed implementation later touches only
// this file's implementation, not any call site. See the plan's Global Constraints for why
// MinIO itself isn't built in this phase.
class UploadStorage {
public:
    virtual ~UploadStorage() = default;
    // bytes is a view (e.g. straight into the HTTP request body), so storing never needs a
    // second full in-memory copy of the upload.
    virtual void Put(const std::string& key, std::string_view bytes) = 0;
    virtual bool Exists(const std::string& key) = 0;
    // Best-effort delete: a missing key (or any filesystem error) is silently ignored, so
    // cleanup code can call it on every exit path without a try/catch of its own.
    virtual void Remove(const std::string& key) = 0;
    // Returns a filesystem path ingest_csv (or any other local reader) can open directly.
    // A future remote-storage implementation would instead download to a temp file here and
    // return that path -- callers never need to know the difference.
    virtual std::string GetPath(const std::string& key) = 0;
};

class LocalDiskStorage : public UploadStorage {
public:
    explicit LocalDiskStorage(std::string root_dir);
    void Put(const std::string& key, std::string_view bytes) override;
    bool Exists(const std::string& key) override;
    void Remove(const std::string& key) override;
    std::string GetPath(const std::string& key) override;

private:
    std::string root_dir_;
};

// Resolves the shared upload root for api_server and worker (PARETO_UPLOAD_DIR, default
// ./data/uploads), as an absolute path, creating it if needed. Throws std::runtime_error when
// it is not a writable directory.
std::string ResolveUploadDir();

}  // namespace pareto_nbd
