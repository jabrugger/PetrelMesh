#include "fb/fb_library.hpp"
#include "core/messages.hpp"

#include <clocale>
#include <filesystem>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace fs = std::filesystem;

namespace petrelmesh {

using FbGetMasterFn = Firebird::IMaster* (CLOOP_CARG*)();

FbLibrary& FbLibrary::instance() {
    static FbLibrary inst;
    return inst;
}

FbLibrary::~FbLibrary() {
    // Do not call dispatcher_->shutdown/release or dlclose/FreeLibrary during static teardown:
    // libfbclient registers its own __cxa_atexit / DllMain cleanup after dlopen/LoadLibrary
    // and may already be torn down before ~FbLibrary runs (LIFO order).
    torn_down_.store(true);
    dispatcher_ = nullptr;
    util_ = nullptr;
    master_ = nullptr;
    handle_ = nullptr;
}

void FbLibrary::load(const std::string& preferred_path) {
    if (torn_down_.load()) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (master_ || torn_down_.load()) return;

#ifndef _WIN32
    const char* loc = std::setlocale(LC_CTYPE, "");
    if (!loc || std::string(loc) == "C" || std::string(loc) == "POSIX") {
        std::setlocale(LC_CTYPE, "C.UTF-8");
    }
#endif

    std::vector<std::string> candidates;
    if (!preferred_path.empty()) candidates.push_back(preferred_path);

#ifdef _WIN32
    char exe_buf[MAX_PATH]{};
    if (GetModuleFileNameA(nullptr, exe_buf, MAX_PATH) > 0) {
        fs::path exe_dir = fs::path(exe_buf).parent_path();
        candidates.push_back((exe_dir / "fbclient.dll").string());
    }
    candidates.push_back("C:\\Program Files\\Firebird\\Firebird_5_0\\fbclient.dll");
    candidates.push_back("C:\\Program Files\\Firebird\\Firebird_4_0\\fbclient.dll");
    candidates.push_back("fbclient.dll");
    candidates.push_back("C:\\Program Files\\Firebird\\Firebird_3_0\\fbclient.dll");
#else
    candidates.push_back("libfbclient.so");
    candidates.push_back("libfbclient.so.2");
    candidates.push_back("/usr/lib/x86_64-linux-gnu/libfbclient.so.2");
    candidates.push_back("/opt/firebird/lib/libfbclient.so");
#endif

    std::string errors;
    for (const auto& cand : candidates) {
#ifdef _WIN32
        HMODULE mod = LoadLibraryA(cand.c_str());
        if (!mod) {
            DWORD err = GetLastError();
            errors += cand + " (Win32 err " + std::to_string(err) + "); ";
            continue;
        }
        auto fn = reinterpret_cast<FbGetMasterFn>(GetProcAddress(mod, "fb_get_master_interface"));
        if (!fn) {
            FreeLibrary(mod);
            errors += cand + " (missing fb_get_master_interface); ";
            continue;
        }
        handle_ = mod;
#else
        void* mod = dlopen(cand.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!mod) {
            const char* dlerr = dlerror();
            errors += cand + " (" + (dlerr ? dlerr : "dlopen failed") + "); ";
            continue;
        }
        auto fn = reinterpret_cast<FbGetMasterFn>(dlsym(mod, "fb_get_master_interface"));
        if (!fn) {
            dlclose(mod);
            errors += cand + " (missing fb_get_master_interface); ";
            continue;
        }
        handle_ = mod;
#endif
        path_ = cand;
        master_ = fn();
        if (!master_) {
#ifdef _WIN32
            FreeLibrary(static_cast<HMODULE>(handle_));
#else
            dlclose(handle_);
#endif
            handle_ = nullptr;
            path_.clear();
            throw FbLibraryError(msg("fb_get_master_interface returned null from: {}", cand));
        }
        util_ = master_->getUtilInterface();
        dispatcher_ = master_->getDispatcher();
        return;
    }

    throw FbLibraryError(msg("Failed to load Firebird client library. Tried: {}", errors));
}

bool FbLibrary::is_loaded() const {
    std::lock_guard<std::mutex> lk(mu_);
    return master_ != nullptr;
}

Firebird::IMaster* FbLibrary::master() {
    if (torn_down_.load()) return nullptr;
    if (!is_loaded()) load();
    return master_;
}

Firebird::IUtil* FbLibrary::util() {
    if (torn_down_.load()) return nullptr;
    if (!is_loaded()) load();
    return util_;
}

Firebird::IProvider* FbLibrary::dispatcher() {
    if (torn_down_.load()) return nullptr;
    if (!is_loaded()) load();
    return dispatcher_;
}

int FbLibrary::client_major() const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!util_) return 0;
    unsigned v = util_->getClientVersion();
    return static_cast<int>((v >> 8) & 0xFF);
}

std::string FbLibrary::loaded_path() const {
    std::lock_guard<std::mutex> lk(mu_);
    return path_;
}

} // namespace petrelmesh
