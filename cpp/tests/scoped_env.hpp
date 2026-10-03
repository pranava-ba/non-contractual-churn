#pragma once
#include <cstdlib>
#include <optional>
#include <string>

namespace pareto_nbd::test {

// Sets (or, with std::nullopt, unsets) one environment variable for the lifetime of the
// object and restores the previous value afterwards, so env-reading helpers can be tested
// for both their default and their override without leaking state into later tests.
class ScopedEnv {
public:
    ScopedEnv(std::string name, std::optional<std::string> value) : name_(std::move(name)) {
        if (const char* old = std::getenv(name_.c_str())) old_ = std::string(old);
        Set(value);
    }
    ~ScopedEnv() { Set(old_); }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

private:
    void Set(const std::optional<std::string>& value) {
#ifdef _WIN32
        // An empty value removes the variable on Windows.
        _putenv_s(name_.c_str(), value ? value->c_str() : "");
#else
        if (value) setenv(name_.c_str(), value->c_str(), 1);
        else unsetenv(name_.c_str());
#endif
    }
    std::string name_;
    std::optional<std::string> old_;
};

}  // namespace pareto_nbd::test
