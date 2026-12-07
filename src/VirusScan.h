#pragma once

#include <string>

namespace odm::virusscan {

enum class Status {
    Clean,
    Threat,
    Unavailable,
    NotFound,
    Error
};

struct Result {
    Status      status    = Status::Error;
    std::string threat;     // threat name when status == Threat
    std::string engine;     // e.g. "Windows Defender"
    std::string detail;     // human-readable summary or error message
    int         exit_code = -1;
};

/// Discrete status string for JSON/UI ("clean", "threat", "unavailable",
/// "not_found", "error").
const char* StatusName(Status s);

/// Locate Windows Defender's MpCmdRun.exe on this machine, or return empty
/// string if it is not installed.
std::string FindDefenderCli();

/// Parse exit code and combined stdout/stderr from MpCmdRun.exe -Scan -ScanType 3.
/// Pure function so threat parsing is unit-tested without real malware samples.
Result ParseMpCmdRunOutput(int exit_code, const std::string& output);

/// Scan a single file on disk using Windows Defender (MpCmdRun.exe).
/// `custom_cli_path` is optional and overrides auto-discovery (used by tests).
Result ScanFile(const std::string& file_path,
                const std::string& custom_cli_path = "",
                unsigned long timeout_ms = 120000);

} // namespace odm::virusscan
