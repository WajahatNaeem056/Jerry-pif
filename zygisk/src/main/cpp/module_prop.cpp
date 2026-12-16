#include "module_prop.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

#ifdef __ANDROID__
#include <android/log.h>
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "PIF", __VA_ARGS__)
#else
#define LOGE(...) ((void) 0)
#endif

namespace pif {
    namespace {

        constexpr size_t kMaxPropReadSize = 64 * 1024;

        bool readFileString(const std::string &path, std::string &out) {
            out.clear();

            const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            if (fd < 0) {
                return false;
            }

            char buffer[1024];
            ssize_t bytes = 0;
            while (true) {
                bytes = read(fd, buffer, sizeof(buffer));
                if (bytes < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    close(fd);
                    out.clear();
                    return false;
                }
                if (bytes == 0) {
                    break;
                }
                if (out.size() + static_cast<size_t>(bytes) > kMaxPropReadSize) {
                    close(fd);
                    out.clear();
                    return false;
                }
                out.append(buffer, static_cast<size_t>(bytes));
            }

            close(fd);
            return true;
        }

        bool writeAll(int fd, const char *data, size_t size) {
            size_t written = 0;
            while (written < size) {
                const ssize_t ret = write(fd, data + written, size - written);
                if (ret < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    return false;
                }
                if (ret == 0) {
                    return false;
                }
                written += static_cast<size_t>(ret);
            }
            return true;
        }

        bool fsyncRetry(int fd) {
            while (fsync(fd) != 0) {
                if (errno == EINTR) {
                    continue;
                }
                return false;
            }
            return true;
        }

        // Matches "Keybox: ..  Pif: <status>  Targets: .." written by JerryManager.
        constexpr std::string_view kPifKey = "Pif: ";
        constexpr std::string_view kPifEnd = "  Targets:";
        constexpr std::string_view kScriptOnly = "Script Only";
        constexpr std::string_view kReboot = "Reboot Required";

        std::string_view labelFor(ModuleProp::Status status) {
            switch (status) {
                case ModuleProp::Status::ScriptOnly: return kScriptOnly;
                case ModuleProp::Status::InjectSuccess: return "Working ✅";
                case ModuleProp::Status::InjectFailure: return "Not Working ❌";
                case ModuleProp::Status::Updated: return kReboot;
                case ModuleProp::Status::Default: break;
            }
            return "Waiting";
        }

        bool replaceFile(const std::string &dir, const std::string &path, std::string_view content) {
            std::string existing;
            if (readFileString(path, existing) && existing == content) {
                return true;
            }

            const std::string tmpPath = dir + "/.pif." + std::to_string(getpid()) + ".tmp";
            const int fd = open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644);
            if (fd < 0) {
                LOGE("[MOD-PROP] failed to create %s: %s", tmpPath.c_str(), strerror(errno));
                return false;
            }
            (void) fchmod(fd, 0644);

            const bool written = writeAll(fd, content.data(), content.size()) && fsyncRetry(fd);
            const bool closed = close(fd) == 0;
            if (!written || !closed || rename(tmpPath.c_str(), path.c_str()) != 0) {
                LOGE("[MOD-PROP] failed to replace %s: %s", path.c_str(), strerror(errno));
                unlink(tmpPath.c_str());
                return false;
            }
            return true;
        }

    } // namespace

    ModuleProp::ModuleProp(std::string moduleDir, std::string scriptOnlyFlag)
            : moduleDir_(std::move(moduleDir)),
              propPath_(moduleDir_ + "/module.prop"),
              statusPath_(moduleDir_ + "/pif.status"),
              updateFlagPath_(moduleDir_ + "/update"),
              scriptOnlyFlagPath_(std::move(scriptOnlyFlag)) {}

    bool ModuleProp::hasUpdateFlag() const {
        return access(updateFlagPath_.c_str(), F_OK) == 0;
    }

    bool ModuleProp::isScriptOnly() const {
        return access(scriptOnlyFlagPath_.c_str(), F_OK) == 0;
    }

    bool ModuleProp::syncInitialStatus() {
        return update(isScriptOnly() ? Status::ScriptOnly : Status::Default);
    }

    bool ModuleProp::update(Status status) {
        std::lock_guard<std::mutex> lock(mutex_);
        return writeStatusLocked(hasUpdateFlag() ? Status::Updated : status);
    }

    bool ModuleProp::syncCurrentStatus() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (hasUpdateFlag()) {
            return writeStatusLocked(Status::Updated);
        }
        if (isScriptOnly()) {
            return writeStatusLocked(Status::ScriptOnly);
        }
        std::string status;
        if (!readFileString(statusPath_, status) || status == kScriptOnly || status == kReboot) {
            return writeStatusLocked(Status::Default);
        }
        return true;
    }

    bool ModuleProp::writeStatusLocked(Status status) const {
        const std::string_view label = labelFor(status);
        // update_description() in JerryManager reads this file.
        const bool saved = replaceFile(moduleDir_, statusPath_, label);

        std::string content;
        if (!readFileString(propPath_, content)) {
            return false;
        }
        size_t start = content.find(kPifKey);
        if (start == std::string::npos) {
            return saved;
        }
        start += kPifKey.size();
        const size_t end = content.find(kPifEnd, start);
        if (end == std::string::npos) {
            return saved;
        }
        content.replace(start, end - start, label);
        return replaceFile(moduleDir_, propPath_, content) && saved;
    }

} // namespace pif
