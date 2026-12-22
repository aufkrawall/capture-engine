#include "unit_test_log_reset.h"

#include <windows.h>

#include <system_error>
#include <vector>

namespace ce::test {

std::size_t ResetLogsOfEarlierTestRun(const std::filesystem::path& logsDirectory, const wchar_t* runMarkerVariable) {
    if (GetEnvironmentVariableW(runMarkerVariable, nullptr, 0) != 0)
        return 0;
    SetEnvironmentVariableW(runMarkerVariable, L"1");

    std::error_code error;
    std::vector<std::filesystem::path> logs;
    for (std::filesystem::directory_iterator entry(logsDirectory, error), end; !error && entry != end;
         entry.increment(error)) {
        std::error_code typeError;
        if (entry->is_regular_file(typeError) && entry->path().extension() == L".log")
            logs.push_back(entry->path());
    }

    std::size_t removed = 0;
    for (const auto& log : logs) {
        std::error_code removeError;
        if (std::filesystem::remove(log, removeError))
            ++removed;
    }
    return removed;
}

}  // namespace ce::test
