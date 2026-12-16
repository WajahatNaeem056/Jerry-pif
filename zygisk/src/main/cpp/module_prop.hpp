#pragma once

#include <mutex>
#include <string>
#include <string_view>

namespace pif {

    // Shows the injection status in the "Pif:" field of module.prop's description.
    // Everything else in the file belongs to JerryManager and is left untouched.
    class ModuleProp {
    public:
        enum class Status {
            Default,
            ScriptOnly,
            InjectSuccess,
            InjectFailure,
            Updated,
        };

        ModuleProp(std::string moduleDir, std::string scriptOnlyFlag);

        bool syncInitialStatus();

        bool update(Status status);

        bool syncCurrentStatus();

        [[nodiscard]] bool isScriptOnly() const;

    private:
        [[nodiscard]] bool hasUpdateFlag() const;

        bool writeStatusLocked(Status status) const;

        std::string moduleDir_;
        std::string propPath_;
        std::string statusPath_;
        std::string updateFlagPath_;
        std::string scriptOnlyFlagPath_;
        std::mutex mutex_;
    };

} // namespace pif
