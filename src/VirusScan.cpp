#include "VirusScan.h"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <thread>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace odm::virusscan {

namespace {

std::string Trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() &&
           std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start &&
           std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

std::string ToLowerAscii(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::vector<std::string> ExtractThreats(const std::string& output) {
    std::vector<std::string> threats;
    std::istringstream ss(output);
    std::string line;
    while (std::getline(ss, line)) {
        const std::string trimmed = Trim(line);
        if (trimmed.empty()) continue;

        const size_t colon = trimmed.find(':');
        if (colon == std::string::npos) continue;

        const std::string key = ToLowerAscii(Trim(trimmed.substr(0, colon)));
        if (key == "threat") {
            const std::string val = Trim(trimmed.substr(colon + 1));
            if (!val.empty() &&
                std::find(threats.begin(), threats.end(), val) == threats.end()) {
                threats.push_back(val);
            }
        }
    }
    return threats;
}

bool OutputMentionsThreatsFound(const std::string& output) {
    const std::string lower = ToLowerAscii(output);
    // "Scanning <path> found 1 threats." (as opposed to "found no threats.")
    size_t pos = lower.find("found ");
    while (pos != std::string::npos) {
        size_t i = pos + 6;
        if (i < lower.size() && std::isdigit(static_cast<unsigned char>(lower[i]))) {
            int count = 0;
            while (i < lower.size() &&
                   std::isdigit(static_cast<unsigned char>(lower[i]))) {
                count = count * 10 + (lower[i] - '0');
                ++i;
            }
            if (count > 0 && lower.compare(i, 7, " threat") == 0) {
                return true;
            }
        }
        pos = lower.find("found ", pos + 6);
    }
    return false;
}

#if defined(_WIN32)

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(
        CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
        nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
        &s[0], n, nullptr, nullptr);
    return s;
}

bool FileExistsW(const std::wstring& path) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES &&
           (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring GetEnvW(const wchar_t* name, const wchar_t* fallback) {
    wchar_t buf[MAX_PATH * 2];
    const DWORD n = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
    if (n > 0 && n < std::size(buf)) {
        return std::wstring(buf, n);
    }
    return fallback ? std::wstring(fallback) : std::wstring();
}

// Standard Windows CommandLineToArgvW quoting so spaces and trailing
// backslashes in paths cannot split arguments or escape the closing quote.
std::wstring QuoteWindowsArg(const std::wstring& arg) {
    std::wstring out;
    out.push_back(L'"');
    size_t backslashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
        } else if (c == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else {
            out.append(backslashes, L'\\');
            backslashes = 0;
            out.push_back(c);
        }
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

#endif // _WIN32

} // namespace

const char* StatusName(Status s) {
    switch (s) {
        case Status::Clean:       return "clean";
        case Status::Threat:      return "threat";
        case Status::Unavailable: return "unavailable";
        case Status::NotFound:    return "not_found";
        case Status::Error:
        default:                  return "error";
    }
}

std::string FindDefenderCli() {
#if defined(_WIN32)
    const std::wstring prog_data = GetEnvW(L"ProgramData", L"C:\\ProgramData");
    const std::wstring platform_dir =
        prog_data + L"\\Microsoft\\Windows Defender\\Platform";

    // 1) Preferred: CurrentVersion symlink maintained by Defender platform updates.
    const std::wstring current = platform_dir + L"\\CurrentVersion\\MpCmdRun.exe";
    if (FileExistsW(current)) {
        return WideToUtf8(current);
    }

    // 2) Fallback: highest versioned Platform subfolder.
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((platform_dir + L"\\*").c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        std::vector<std::wstring> versions;
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                const std::wstring name = fd.cFileName;
                if (name != L"." && name != L".." && name != L"CurrentVersion") {
                    versions.push_back(name);
                }
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);

        std::sort(versions.begin(), versions.end(), std::greater<std::wstring>());
        for (const auto& ver : versions) {
            const std::wstring candidate = platform_dir + L"\\" + ver + L"\\MpCmdRun.exe";
            if (FileExistsW(candidate)) {
                return WideToUtf8(candidate);
            }
        }
    }

    // 3) Inbox Windows Defender path.
    const std::wstring prog_files = GetEnvW(L"ProgramFiles", L"C:\\Program Files");
    const std::wstring inbox = prog_files + L"\\Windows Defender\\MpCmdRun.exe";
    if (FileExistsW(inbox)) {
        return WideToUtf8(inbox);
    }
#endif
    return {};
}

Result ParseMpCmdRunOutput(int exit_code, const std::string& output) {
    Result r;
    r.engine = "Windows Defender";
    r.exit_code = exit_code;

    const std::vector<std::string> threats = ExtractThreats(output);
    const bool detected = (exit_code == 2) || !threats.empty() ||
                          OutputMentionsThreatsFound(output);

    if (detected) {
        r.status = Status::Threat;
        if (!threats.empty()) {
            r.threat = threats[0];
            if (threats.size() > 1) {
                r.threat += " (+" + std::to_string(threats.size() - 1) + " more)";
            }
        } else {
            r.threat = "Malware detected";
        }
        r.detail = "Threat detected: " + r.threat;
        return r;
    }

    if (exit_code == 0) {
        r.status = Status::Clean;
        r.detail = "No threats found.";
        return r;
    }

    r.status = Status::Error;
    // Pick the last informative non-empty line from Defender's output as detail.
    std::istringstream ss(output);
    std::string line;
    std::string best;
    while (std::getline(ss, line)) {
        const std::string t = Trim(line);
        if (!t.empty()) best = t;
    }
    if (!best.empty()) {
        r.detail = best;
    } else {
        r.detail = "Windows Defender exited with code " + std::to_string(exit_code) + ".";
    }
    return r;
}

Result ScanFile(const std::string& file_path,
                const std::string& custom_cli_path,
                unsigned long timeout_ms) {
    Result r;
    r.engine = "Windows Defender";

#if !defined(_WIN32)
    (void)file_path;
    (void)custom_cli_path;
    (void)timeout_ms;
    r.status = Status::Unavailable;
    r.detail = "Windows Defender scanning is only available on Windows.";
    return r;
#else
    if (file_path.empty()) {
        r.status = Status::NotFound;
        r.detail = "No file path provided.";
        return r;
    }

    const std::wstring wfile = Utf8ToWide(file_path);
    if (wfile.empty() || !FileExistsW(wfile)) {
        r.status = Status::NotFound;
        r.detail = "File not found on disk.";
        return r;
    }

    const std::string cli_utf8 = custom_cli_path.empty()
                                     ? FindDefenderCli()
                                     : custom_cli_path;
    if (cli_utf8.empty()) {
        r.status = Status::Unavailable;
        r.detail = "Windows Defender (MpCmdRun.exe) was not found on this system.";
        return r;
    }

    const std::wstring wcli = Utf8ToWide(cli_utf8);
    if (wcli.empty() || !FileExistsW(wcli)) {
        r.status = Status::Unavailable;
        r.detail = "Windows Defender (MpCmdRun.exe) was not found on this system.";
        return r;
    }

    // Create an anonymous pipe for capturing stdout + stderr without a console.
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hRead = nullptr;
    HANDLE hWrite = nullptr;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) {
        r.status = Status::Error;
        r.detail = "Could not create pipe for Windows Defender.";
        return r;
    }
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;
    si.hStdInput = INVALID_HANDLE_VALUE;

    PROCESS_INFORMATION pi{};
    std::wstring cmd = QuoteWindowsArg(wcli) +
                       L" -Scan -ScanType 3 -File " +
                       QuoteWindowsArg(wfile) +
                       L" -DisableRemediation";

    const BOOL ok = CreateProcessW(
        wcli.c_str(),
        &cmd[0],
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi);

    // Close the write end in the parent so ReadFile terminates once the child exits.
    CloseHandle(hWrite);

    if (!ok) {
        CloseHandle(hRead);
        r.status = Status::Error;
        r.detail = "Failed to launch Windows Defender (error " +
                   std::to_string(GetLastError()) + ").";
        return r;
    }

    // Drain the pipe on a helper thread so large output cannot deadlock WaitForSingleObject.
    std::string output;
    std::thread reader([hRead, &output] {
        constexpr size_t kMaxOutputBytes = 64 * 1024;
        char buf[2048];
        DWORD got = 0;
        while (ReadFile(hRead, buf, sizeof(buf), &got, nullptr) && got > 0) {
            if (output.size() < kMaxOutputBytes) {
                const size_t take = std::min<size_t>(got, kMaxOutputBytes - output.size());
                output.append(buf, take);
            }
        }
    });

    const DWORD wait_rc = WaitForSingleObject(pi.hProcess, timeout_ms);
    if (wait_rc == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        reader.join();
        CloseHandle(hRead);
        r.status = Status::Error;
        r.detail = "Windows Defender scan timed out.";
        return r;
    }

    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    reader.join();
    CloseHandle(hRead);

    return ParseMpCmdRunOutput(static_cast<int>(exit_code), output);
#endif
}

} // namespace odm::virusscan
