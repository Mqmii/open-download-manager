// Verifies Windows Defender CLI output parsing and file-scanning edge cases.

#include "VirusScan.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace fs = std::filesystem;
using namespace odm::virusscan;

static int g_failures = 0;

static void Check(bool cond, const std::string& label) {
    if (!cond) {
        std::cerr << "FAIL: " << label << "\n";
        ++g_failures;
    }
}

int main() {
    // 1. Clean output (exit code 0).
    {
        const std::string out =
            "Scan starting...\r\n"
            "Scan finished.\r\n"
            "Scanning C:\\Downloads\\readme.txt found no threats.\r\n";
        const Result r = ParseMpCmdRunOutput(0, out);
        Check(r.status == Status::Clean, "clean status on exit 0");
        Check(r.threat.empty(), "clean has empty threat");
        Check(r.engine == "Windows Defender", "clean reports Windows Defender engine");
    }

    // 2. Single threat output (exit code 2).
    {
        const std::string out =
            "Scan starting...\r\n"
            "Scan finished.\r\n"
            "Scanning C:\\Downloads\\bad.exe found 1 threats.\r\n"
            "\r\n"
            "<LIST OF FOUND THREATS>\r\n"
            "Threat                  : Trojan:Win32/Wacatac.B!ml\r\n"
            "Resources               : 1 total\r\n"
            "    file                : C:\\Downloads\\bad.exe\r\n";
        const Result r = ParseMpCmdRunOutput(2, out);
        Check(r.status == Status::Threat, "threat status on exit 2");
        Check(r.threat == "Trojan:Win32/Wacatac.B!ml", "threat name extracted");
        Check(r.exit_code == 2, "exit code preserved");
    }

    // 3. Multiple distinct threats.
    {
        const std::string out =
            "Scanning C:\\Downloads\\archive.zip found 2 threats.\r\n"
            "Threat : Trojan:Win32/First\r\n"
            "Threat : Backdoor:Win32/Second\r\n"
            "Threat : Trojan:Win32/First\r\n"; // duplicate should be deduped
        const Result r = ParseMpCmdRunOutput(2, out);
        Check(r.status == Status::Threat, "multi-threat status");
        Check(r.threat == "Trojan:Win32/First (+1 more)",
              "multi-threat summary deduplicates and counts extras");
    }

    // 4. Exit code 2 without a Threat line still reports Threat.
    {
        const Result r = ParseMpCmdRunOutput(2, "Scanning file found 1 threats.\n");
        Check(r.status == Status::Threat, "exit 2 without Threat line still Threat");
        Check(r.threat == "Malware detected", "fallback threat label");
    }

    // 5. Non-zero error exit code without threats.
    {
        const std::string out =
            "Scan starting...\r\n"
            "CmdTool: Failed with hr = 0x80508023.\r\n";
        const Result r = ParseMpCmdRunOutput(-2142207965, out);
        Check(r.status == Status::Error, "error status on failure exit code");
        Check(r.detail.find("0x80508023") != std::string::npos,
              "error detail captures Defender failure line");
    }

    // 6. Missing / empty file path -> NotFound.
    {
        const Result r1 = ScanFile("");
        Check(r1.status == Status::NotFound, "empty path -> NotFound");

        const fs::path missing = fs::temp_directory_path() / "odm_nonexistent_virus_scan_file.bin";
        std::error_code ec;
        fs::remove(missing, ec);
        const Result r2 = ScanFile(missing.u8string());
        Check(r2.status == Status::NotFound, "missing file -> NotFound");
    }

    // 7. Existing harmless file + missing CLI -> Unavailable.
    const fs::path tmp = fs::temp_directory_path() / "odm virus scan test.txt";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f << "Open Download Manager harmless test payload.\n";
    }

    {
        const fs::path fake_cli = fs::temp_directory_path() / "odm_missing_mpcmdrun.exe";
        const Result r = ScanFile(tmp.u8string(), fake_cli.u8string());
        Check(r.status == Status::Unavailable, "missing CLI -> Unavailable");
    }

    // 8. Live scan of the harmless temp file with spaces in its name if Defender is installed.
    const std::string defender = FindDefenderCli();
    if (!defender.empty()) {
        const Result r = ScanFile(tmp.u8string(), defender);
        Check(r.status == Status::Clean,
              "live Windows Defender scan of harmless file with spaces -> Clean (got " +
                  std::string(StatusName(r.status)) + ": " + r.detail + ")");
    }

    std::error_code ec;
    fs::remove(tmp, ec);

    if (g_failures > 0) {
        std::cerr << g_failures << " check(s) failed.\n";
        return 1;
    }
    std::cout << "PASS: virus_scan_test\n";
    return 0;
}
