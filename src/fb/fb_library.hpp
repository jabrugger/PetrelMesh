#pragma once

#include <firebird/Interface.h>
#include <atomic>
#include <mutex>
#include <stdexcept>
#include <string>

namespace petrelmesh {

class FbLibraryError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class FbLibrary {
public:
    static FbLibrary& instance();

    void load(const std::string& preferred_path = "");
    bool is_loaded() const;

    Firebird::IMaster* master();
    Firebird::IUtil* util();
    Firebird::IProvider* dispatcher();

    int client_major() const;
    std::string loaded_path() const;

private:
    FbLibrary() = default;
    ~FbLibrary();
    FbLibrary(const FbLibrary&) = delete;
    FbLibrary& operator=(const FbLibrary&) = delete;

    mutable std::mutex mu_;
    std::atomic<bool> torn_down_{false};
    void* handle_ = nullptr;
    std::string path_;
    Firebird::IMaster* master_ = nullptr;
    Firebird::IUtil* util_ = nullptr;
    Firebird::IProvider* dispatcher_ = nullptr;
};

} // namespace petrelmesh
