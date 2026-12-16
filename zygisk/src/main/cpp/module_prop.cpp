#include "module_prop.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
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

        constexpr std::string_view kDescriptionKey = "description=";
        constexpr std::string_view kScriptOnlyTag = "[⏹ Script-only mode enabled, not injecting] ";
        constexpr std::string_view kSuccessTag = "[✅ Working, module is loaded] ";
        constexpr std::string_view kFailureTag = "[❌ Injection failed, check logs for details] ";
        constexpr std::string_view kUpdatedTag = "[🔄 Module is updated, reboot to take effect] ";

        std::string_view tagFor(ModuleProp::Status status) {
            switch (status) {
                case ModuleProp::Status::ScriptOnly: return kScriptOnlyTag;
                case ModuleProp::Status::InjectSuccess: return kSuccessTag;
                case ModuleProp::Status::InjectFailure: return kFailureTag;
                case ModuleProp::Status::Updated: return kUpdatedTag;
                case ModuleProp::Status::Default: break;
            }
            return {};
        }

        // Position right after "description=", or npos.
        size_t descriptionStart(const std::string &content) {
            size_t pos = 0;
            while (pos < content.size()) {
                if (content.compare(pos, kDescriptionKey.size(), kDescriptionKey) == 0) {
                    return pos + kDescriptionKey.size();
                }
                const size_t next = content.find('\n', pos);
                if (next == std::string::npos) {
                    break;
                }
                pos = next + 1;
            }
            return std::string::npos;
        }

        bool hasTagAt(const std::string &content, size_t pos, std::string_view tag) {
            return content.compare(pos, tag.size(), tag) == 0;
        }

    } // namespace

    ModuleProp::ModuleProp(std::string moduleDir, std::string scriptOnlyFlag)
            : moduleDir_(std::move(moduleDir)),
              propPath_(moduleDir_ + "/module.prop"),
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
        std::string content;
        if (!readFileString(propPath_, content)) {
            return false;
        }
        const size_t start = descriptionStart(content);
        if (start != std::string::npos && (hasTagAt(content, start, kScriptOnlyTag) ||
                                           hasTagAt(content, start, kUpdatedTag))) {
            return writeStatusLocked(Status::Default);
        }
        return true;
    }

    bool ModuleProp::writeStatusLocked(Status status) const {
        std::string content;
        if (!readFileString(propPath_, content)) {
            return false;
        }
        const size_t start = descriptionStart(content);
        if (start == std::string::npos) {
            return false;
        }

        const std::string existing = content;
        for (const auto tag : {kScriptOnlyTag, kSuccessTag, kFailureTag, kUpdatedTag}) {
            if (hasTagAt(content, start, tag)) {
                content.erase(start, tag.size());
                break;
            }
        }
        content.insert(start, tagFor(status));
        if (content == existing) {
            return true;
        }

        char tmpSuffix[64];
        const auto pid = static_cast<long>(getpid());
        const auto tid = static_cast<long>(syscall(SYS_gettid));
        snprintf(tmpSuffix, sizeof(tmpSuffix), "/.module.prop.%ld.%ld.tmp", pid, tid);
        const std::string tmpPath = moduleDir_ + tmpSuffix;

        const int fd = open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644);
        if (fd < 0) {
            LOGE("[MOD-PROP] failed to create temp file %s: %s", tmpPath.c_str(), strerror(errno));
            return false;
        }

        (void) fchmod(fd, 0644);

        const bool written = writeAll(fd, content.data(), content.size());
        [[maybe_unused]] int savedErrno = written ? 0 : errno;
        const bool synced = written && fsyncRetry(fd);
        if (written && !synced) {
            savedErrno = errno;
        }
        const bool closed = (close(fd) == 0);
        if (synced && !closed) {
            savedErrno = errno;
        }

        if (!written || !synced || !closed) {
            LOGE("[MOD-PROP] failed to write temp file %s: %s", tmpPath.c_str(), strerror(savedErrno));
            unlink(tmpPath.c_str());
            return false;
        }

        if (rename(tmpPath.c_str(), propPath_.c_str()) != 0) {
            LOGE("[MOD-PROP] failed to replace %s: %s", propPath_.c_str(), strerror(errno));
            unlink(tmpPath.c_str());
            return false;
        }

        const int dirFd = open(moduleDir_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dirFd >= 0) {
            (void) fsyncRetry(dirFd);
            close(dirFd);
        }

        return true;
    }

} // namespace pif
