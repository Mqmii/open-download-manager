#include "UpdateCheck.h"

#include "BridgeServer.h"   // ParseSimpleJson
#include "Checksum.h"       // VerifyFile
#include "Downloader.h"     // ApplyTlsPolicy

#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <thread>
#include <vector>

#if defined(_WIN32)
  #define WIN32_LEAN_AND_MEAN
  #define NOMINMAX
  #include <windows.h>
  #include <shellapi.h>
#endif

#ifndef ODM_VERSION
  #define ODM_VERSION "0.0.0"
#endif

namespace odm {
namespace updates {

namespace fs = std::filesystem;

const char* const kReleasesUrl =
    "https://github.com/Mqmii/open-download-manager/releases/latest";

namespace {

constexpr const char* kApiUrl =
    "https://api.github.com/repos/Mqmii/open-download-manager/releases/latest";
constexpr const char* kTrustedAssetPrefix =
    "https://github.com/Mqmii/open-download-manager/releases/download/";
constexpr long long kCheckInterval = 24 * 60 * 60;   // seconds
constexpr size_t    kMaxBody = 512 * 1024;
constexpr uint64_t  kMaxZipBytes = 512ULL * 1024 * 1024;

std::atomic<bool> g_install_in_progress{false};

std::string ToLowerAscii(std::string s) {
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool EndsWithInsensitive(const std::string& s, const std::string& suffix) {
    if (s.size() < suffix.size()) return false;
    return ToLowerAscii(s.substr(s.size() - suffix.size())) == ToLowerAscii(suffix);
}

bool StartsWithInsensitive(const std::string& s, const std::string& prefix) {
    if (s.size() < prefix.size()) return false;
    return ToLowerAscii(s.substr(0, prefix.size())) == ToLowerAscii(prefix);
}

// "v0.2.4" / "0.2.4" -> {0, 2, 4}. Empty on anything that isn't a plain
// dotted number, which is what keeps a moved branch tag or a "nightly" out.
std::vector<long> VersionParts(const std::string& v) {
    std::vector<long> parts;
    size_t i = (!v.empty() && (v[0] == 'v' || v[0] == 'V')) ? 1 : 0;
    if (i >= v.size()) return {};
    while (i < v.size()) {
        size_t start = i;
        while (i < v.size() && std::isdigit(static_cast<unsigned char>(v[i]))) ++i;
        if (i == start) return {};                    // empty component
        parts.push_back(std::atol(v.substr(start, i - start).c_str()));
        if (i == v.size()) break;
        if (v[i] != '.') return {};                   // "-rc1", junk, ...
        ++i;
        if (i == v.size()) return {};                 // trailing dot
    }
    return parts;
}

std::string StripLeadingV(const std::string& tag) {
    return (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) ? tag.substr(1) : tag;
}

// Minimal JSON cursor for reading the release's `assets` array without adding
// a third-party JSON dependency.
struct JsonScan {
    const char* p;
    const char* end;

    void skip_ws() {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    }
    bool eat(char c) {
        skip_ws();
        if (p < end && *p == c) { ++p; return true; }
        return false;
    }
    bool peek(char c) {
        skip_ws();
        return p < end && *p == c;
    }
};

bool ReadJsonString(JsonScan& c, std::string& out) {
    if (!c.eat('"')) return false;
    out.clear();
    while (c.p < c.end) {
        char ch = *c.p++;
        if (ch == '"') return true;
        if (ch == '\\') {
            if (c.p >= c.end) return false;
            char esc = *c.p++;
            switch (esc) {
                case '"':  out.push_back('"');  break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/');  break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u': {
                    if (c.end - c.p < 4) return false;
                    unsigned int cp = 0;
                    for (int i = 0; i < 4; ++i) {
                        char h = c.p[i];
                        cp <<= 4;
                        if (h >= '0' && h <= '9') cp |= static_cast<unsigned int>(h - '0');
                        else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned int>(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned int>(h - 'A' + 10);
                        else return false;
                    }
                    c.p += 4;
                    if (cp < 0x80) out.push_back(static_cast<char>(cp));
                    else if (cp < 0x800) {
                        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                    } else {
                        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                    }
                    break;
                }
                default: return false;
            }
        } else {
            out.push_back(ch);
        }
    }
    return false;
}

bool SkipJsonVal(JsonScan& c, int depth = 0) {
    if (depth > 16) return false;
    c.skip_ws();
    if (c.p >= c.end) return false;
    if (*c.p == '"') {
        std::string tmp;
        return ReadJsonString(c, tmp);
    }
    if (c.eat('{')) {
        if (c.eat('}')) return true;
        while (true) {
            std::string k;
            if (!ReadJsonString(c, k) || !c.eat(':') || !SkipJsonVal(c, depth + 1))
                return false;
            if (c.eat(',')) continue;
            return c.eat('}');
        }
    }
    if (c.eat('[')) {
        if (c.eat(']')) return true;
        while (true) {
            if (!SkipJsonVal(c, depth + 1)) return false;
            if (c.eat(',')) continue;
            return c.eat(']');
        }
    }
    const char* start = c.p;
    while (c.p < c.end && *c.p != ',' && *c.p != '}' && *c.p != ']' &&
           *c.p != ' ' && *c.p != '\t' && *c.p != '\r' && *c.p != '\n')
        ++c.p;
    return c.p > start;
}

bool ReadJsonUint(JsonScan& c, uint64_t& out) {
    c.skip_ws();
    const char* start = c.p;
    uint64_t val = 0;
    while (c.p < c.end && std::isdigit(static_cast<unsigned char>(*c.p))) {
        val = val * 10 + static_cast<uint64_t>(*c.p - '0');
        ++c.p;
    }
    if (c.p == start) return false;
    out = val;
    return true;
}

struct RawAsset {
    std::string name;
    std::string url;
    std::string digest;
    uint64_t    size = 0;
};

bool ParseAssetObject(JsonScan& c, RawAsset& out) {
    if (!c.eat('{')) return false;
    if (c.eat('}')) return true;
    while (true) {
        std::string key;
        if (!ReadJsonString(c, key) || !c.eat(':')) return false;
        if (key == "name" && c.peek('"')) {
            if (!ReadJsonString(c, out.name)) return false;
        } else if (key == "browser_download_url" && c.peek('"')) {
            if (!ReadJsonString(c, out.url)) return false;
        } else if (key == "digest" && c.peek('"')) {
            if (!ReadJsonString(c, out.digest)) return false;
        } else if (key == "size") {
            c.skip_ws();
            if (c.p < c.end && std::isdigit(static_cast<unsigned char>(*c.p))) {
                if (!ReadJsonUint(c, out.size)) return false;
            } else if (!SkipJsonVal(c)) {
                return false;
            }
        } else if (!SkipJsonVal(c)) {
            return false;
        }
        if (c.eat(',')) continue;
        return c.eat('}');
    }
}

std::string NormalizeSha256Digest(const std::string& digest) {
    if (digest.empty()) return {};
    std::string hex = digest;
    if (StartsWithInsensitive(hex, "sha256:")) hex = hex.substr(7);
    if (hex.size() != 64) return {};
    for (char& ch : hex) {
        if (!std::isxdigit(static_cast<unsigned char>(ch))) return {};
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return hex;
}

size_t Collect(char* ptr, size_t size, size_t nmemb, void* ud) {
    auto* out = static_cast<std::string*>(ud);
    const size_t n = size * nmemb;
    if (out->size() + n > kMaxBody) return 0;         // absurd body: give up
    out->append(ptr, n);
    return n;
}

#if defined(_WIN32)
std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (len <= 0) return {};
    std::wstring w(static_cast<size_t>(len - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), len);
    return w;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string s(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), len, nullptr, nullptr);
    return s;
}

std::wstring ExeDirWide() {
    wchar_t buf[MAX_PATH] = {0};
    if (!GetModuleFileNameW(nullptr, buf, MAX_PATH)) return {};
    return fs::path(buf).parent_path().wstring();
}
#endif

std::string ExeDir() {
#if defined(_WIN32)
    return WideToUtf8(ExeDirWide());
#else
    return {};
#endif
}

// True when a check is due. Writes the stamp as it says yes, so a failing
// check costs one request a day rather than one per launch.
bool DueForCheck() {
    const std::string dir = ExeDir();
    if (dir.empty()) return true;         // no stamp possible: check anyway
    std::error_code ec;
    const fs::path stamp = fs::u8path(dir) / "update.stamp";
    const auto now = std::time(nullptr);
    if (fs::exists(stamp, ec)) {
        long long last = 0;
#if defined(_WIN32)
        FILE* f = nullptr;
        if (_wfopen_s(&f, stamp.c_str(), L"rb") == 0 && f) {
            char b[32] = {0};
            fread(b, 1, sizeof(b) - 1, f);
            fclose(f);
            last = atoll(b);
        }
#endif
        if (last > 0 && now - last < kCheckInterval) return false;
    }
#if defined(_WIN32)
    FILE* f = nullptr;
    if (_wfopen_s(&f, stamp.c_str(), L"wb") == 0 && f) {
        fprintf(f, "%lld", static_cast<long long>(now));
        fclose(f);
    }
#endif
    return true;
}

#if defined(_WIN32)
bool IsDirectoryWritable(const fs::path& dir) {
    const fs::path probe = dir / (".odm_upd_probe_" + std::to_string(GetCurrentProcessId()));
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

// Run a hidden child process and wait up to `timeout_ms` for it to finish.
bool RunHiddenProcess(const std::wstring& cmdline, DWORD timeout_ms, DWORD* out_exit) {
    std::wstring mutable_cmd = cmdline;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    const DWORD wait = WaitForSingleObject(pi.hProcess, timeout_ms);
    DWORD code = 1;
    if (wait == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &code);
    } else {
        TerminateProcess(pi.hProcess, 1);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (out_exit) *out_exit = code;
    return wait == WAIT_OBJECT_0 && code == 0;
}

std::wstring QuoteArg(const std::wstring& s) {
    std::wstring out = L"\"";
    for (wchar_t ch : s) {
        if (ch == L'"') out += L"\\\"";
        else out.push_back(ch);
    }
    out += L"\"";
    return out;
}

std::string EscapePsSingleQuoted(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char ch : s) {
        if (ch == '\'') out += "''";
        else out.push_back(ch);
    }
    return out;
}

bool ExtractZipWindows(const fs::path& zip_path, const fs::path& extract_dir,
                       std::string* out_error) {
    std::error_code ec;
    fs::create_directories(extract_dir, ec);
    if (ec) {
        if (out_error) *out_error = "Could not create extraction folder.";
        return false;
    }

    // Fast path: Windows 10 1803+ ships bsdtar in System32, which unpacks a
    // 50 MB ZIP in under a second (PowerShell Expand-Archive takes ~5-10s).
    wchar_t sysdir[MAX_PATH] = {0};
    if (GetSystemDirectoryW(sysdir, MAX_PATH)) {
        const fs::path tar = fs::path(sysdir) / L"tar.exe";
        if (fs::exists(tar, ec)) {
            DWORD exit_code = 1;
            const std::wstring cmd = QuoteArg(tar.wstring()) + L" -xf " +
                                     QuoteArg(zip_path.wstring()) + L" -C " +
                                     QuoteArg(extract_dir.wstring());
            if (RunHiddenProcess(cmd, 120000, &exit_code)) return true;
        }
    }

    // Fallback: PowerShell Expand-Archive.
    const std::string ps_cmd =
        "Expand-Archive -LiteralPath '" + EscapePsSingleQuoted(WideToUtf8(zip_path.wstring())) +
        "' -DestinationPath '" + EscapePsSingleQuoted(WideToUtf8(extract_dir.wstring())) +
        "' -Force";
    DWORD exit_code = 1;
    const std::wstring cmd =
        L"powershell.exe -NoProfile -NonInteractive -WindowStyle Hidden "
        L"-ExecutionPolicy Bypass -Command " + QuoteArg(Utf8ToWide(ps_cmd));
    if (RunHiddenProcess(cmd, 180000, &exit_code)) return true;

    if (out_error) *out_error = "Could not extract the update archive.";
    return false;
}
#endif

struct DownloadSink {
    FILE*       fp = nullptr;
    uint64_t    written = 0;
    uint64_t    expected_size = 0;
    int         last_pct = -1;
    std::chrono::steady_clock::time_point last_emit{};
    std::function<void(const InstallProgress&)> on_progress;
};

size_t WriteUpdateChunk(char* ptr, size_t size, size_t nmemb, void* ud) {
    auto* sink = static_cast<DownloadSink*>(ud);
    const size_t n = size * nmemb;
    if (sink->written + n > kMaxZipBytes) return 0;
    if (std::fwrite(ptr, 1, n, sink->fp) != n) return 0;
    sink->written += n;
    return n;
}

int OnUpdateXferInfo(void* ud, curl_off_t dltotal, curl_off_t dlnow,
                     curl_off_t, curl_off_t) {
    auto* sink = static_cast<DownloadSink*>(ud);
    if (!sink || !sink->on_progress) return 0;
    const double total = dltotal > 0
        ? static_cast<double>(dltotal)
        : static_cast<double>(sink->expected_size);
    int pct = -1;
    if (total > 0.0) {
        pct = static_cast<int>((static_cast<double>(dlnow) * 100.0) / total);
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
    }
    const auto now = std::chrono::steady_clock::now();
    if (pct != sink->last_pct &&
        (sink->last_pct < 0 || pct == 100 ||
         std::chrono::duration_cast<std::chrono::milliseconds>(now - sink->last_emit).count() >= 150)) {
        sink->last_pct = pct;
        sink->last_emit = now;
        sink->on_progress({"downloading", pct, ""});
    }
    return 0;
}

bool DownloadUpdateZip(const ReleaseInfo& info, const fs::path& dest_zip,
                       const std::function<void(const InstallProgress&)>& on_progress,
                       std::string* out_error) {
    if (!IsTrustedReleaseAssetUrl(info.download_url)) {
        if (out_error) *out_error = "Untrusted release download URL.";
        return false;
    }

    const fs::path part_path = dest_zip.wstring() + L".part";
    FILE* fp = nullptr;
#if defined(_WIN32)
    if (_wfopen_s(&fp, part_path.c_str(), L"wb") != 0 || !fp) {
        if (out_error) *out_error = "Could not create temporary update file.";
        return false;
    }
#else
    fp = std::fopen(part_path.string().c_str(), "wb");
    if (!fp) {
        if (out_error) *out_error = "Could not create temporary update file.";
        return false;
    }
#endif

    CURL* curl = curl_easy_init();
    if (!curl) {
        std::fclose(fp);
        if (out_error) *out_error = "Could not initialize HTTP client.";
        return false;
    }
    ApplyTlsPolicy(curl);

    DownloadSink sink;
    sink.fp = fp;
    sink.expected_size = info.size;
    sink.on_progress = on_progress;

    curl_easy_setopt(curl, CURLOPT_URL, info.download_url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "https");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "ODM/" ODM_VERSION);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteUpdateChunk);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, OnUpdateXferInfo);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &sink);

    const CURLcode rc = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_easy_cleanup(curl);
    std::fclose(fp);

    if (rc != CURLE_OK || sink.written == 0) {
        std::error_code ec;
        fs::remove(part_path, ec);
        if (out_error) {
            std::ostringstream os;
            os << "Update download failed (" << curl_easy_strerror(rc);
            if (http_code > 0) os << ", HTTP " << http_code;
            os << ").";
            *out_error = os.str();
        }
        return false;
    }

    std::error_code ec;
    fs::rename(part_path, dest_zip, ec);
    if (ec) {
        fs::remove(part_path, ec);
        if (out_error) *out_error = "Could not finalize downloaded archive.";
        return false;
    }
    return true;
}

#if defined(_WIN32)
// Write and spawn the detached PowerShell helper that waits for our PID to
// exit, copies the verified extracted payload over `target_dir`, relaunches
// ODM.exe, and deletes the temporary staging folder.
bool LaunchApplyHelper(const fs::path& stage_dir,
                       const fs::path& payload_dir,
                       const fs::path& target_dir,
                       std::string* out_error) {
    const fs::path script_path = stage_dir / L"apply_update.ps1";
    const DWORD pid = GetCurrentProcessId();

    // UTF-8 with BOM so Windows PowerShell 5.1 reads non-ASCII paths cleanly.
    const std::string script =
        "param(\r\n"
        "  [int]$TargetPid,\r\n"
        "  [string]$SourceDir,\r\n"
        "  [string]$TargetDir,\r\n"
        "  [string]$StageDir\r\n"
        ")\r\n"
        "$ErrorActionPreference = 'Stop'\r\n"
        "for ($i = 0; $i -lt 200; $i++) {\r\n"
        "  if (-not (Get-Process -Id $TargetPid -ErrorAction SilentlyContinue)) { break }\r\n"
        "  Start-Sleep -Milliseconds 150\r\n"
        "}\r\n"
        "Start-Sleep -Milliseconds 300\r\n"
        "$srcNorm = [System.IO.Path]::GetFullPath($SourceDir).TrimEnd('\\')\r\n"
        "Get-ChildItem -LiteralPath $SourceDir -Recurse -Force | ForEach-Object {\r\n"
        "  $rel = $_.FullName.Substring($srcNorm.Length).TrimStart('\\')\r\n"
        "  if (-not $rel) { return }\r\n"
        "  $dst = Join-Path $TargetDir $rel\r\n"
        "  if ($_.PSIsContainer) {\r\n"
        "    if (-not (Test-Path -LiteralPath $dst)) {\r\n"
        "      New-Item -ItemType Directory -Path $dst -Force | Out-Null\r\n"
        "    }\r\n"
        "    return\r\n"
        "  }\r\n"
        "  $parent = Split-Path -Parent $dst\r\n"
        "  if (-not (Test-Path -LiteralPath $parent)) {\r\n"
        "    New-Item -ItemType Directory -Path $parent -Force | Out-Null\r\n"
        "  }\r\n"
        "  for ($try = 0; $try -lt 8; $try++) {\r\n"
        "    try {\r\n"
        "      Copy-Item -LiteralPath $_.FullName -Destination $dst -Force\r\n"
        "      break\r\n"
        "    } catch {\r\n"
        "      if ($try -eq 7) { throw }\r\n"
        "      Start-Sleep -Milliseconds 250\r\n"
        "    }\r\n"
        "  }\r\n"
        "}\r\n"
        "Remove-Item -LiteralPath (Join-Path $TargetDir 'update.stamp') -Force -ErrorAction SilentlyContinue\r\n"
        "$exe = Join-Path $TargetDir 'ODM.exe'\r\n"
        "if (Test-Path -LiteralPath $exe) {\r\n"
        "  Start-Process -FilePath $exe -WorkingDirectory $TargetDir\r\n"
        "}\r\n"
        "Start-Sleep -Milliseconds 500\r\n"
        "Remove-Item -LiteralPath $StageDir -Recurse -Force -ErrorAction SilentlyContinue\r\n";

    {
        FILE* f = nullptr;
        if (_wfopen_s(&f, script_path.c_str(), L"wb") != 0 || !f) {
            if (out_error) *out_error = "Could not write update installer script.";
            return false;
        }
        static const unsigned char kBom[3] = {0xEF, 0xBB, 0xBF};
        const bool ok = std::fwrite(kBom, 1, 3, f) == 3 &&
                        std::fwrite(script.data(), 1, script.size(), f) == script.size();
        std::fclose(f);
        if (!ok) {
            if (out_error) *out_error = "Could not write update installer script.";
            return false;
        }
    }

    const std::wstring params =
        L"-NoProfile -NonInteractive -WindowStyle Hidden -ExecutionPolicy Bypass -File " +
        QuoteArg(script_path.wstring()) +
        L" -TargetPid " + std::to_wstring(pid) +
        L" -SourceDir " + QuoteArg(payload_dir.wstring()) +
        L" -TargetDir " + QuoteArg(target_dir.wstring()) +
        L" -StageDir " + QuoteArg(stage_dir.wstring());

    if (IsDirectoryWritable(target_dir)) {
        std::wstring cmd = L"powershell.exe " + params;
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
                            CREATE_NO_WINDOW | DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP,
                            nullptr, nullptr, &si, &pi)) {
            if (out_error) *out_error = "Could not start the update helper.";
            return false;
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    }

    // Protected install location (e.g. Program Files): request UAC elevation
    // only when we cannot write to the application directory directly.
    HINSTANCE h = ShellExecuteW(nullptr, L"runas", L"powershell.exe",
                                params.c_str(), nullptr, SW_HIDE);
    if (reinterpret_cast<intptr_t>(h) <= 32) {
        if (out_error) *out_error = "Administrator permission is required to update this folder.";
        return false;
    }
    return true;
}
#endif

}  // namespace

bool IsNewerVersion(const std::string& tag, const std::string& current) {
    const std::vector<long> a = VersionParts(tag);
    const std::vector<long> b = VersionParts(current);
    if (a.empty() || b.empty()) return false;
    for (size_t i = 0; i < a.size() || i < b.size(); ++i) {
        const long x = i < a.size() ? a[i] : 0;   // 0.2 and 0.2.0 are the same
        const long y = i < b.size() ? b[i] : 0;
        if (x != y) return x > y;
    }
    return false;
}

bool IsTrustedReleaseAssetUrl(const std::string& url) {
    if (url.rfind(kTrustedAssetPrefix, 0) != 0) return false;
    const std::string tail = url.substr(std::strlen(kTrustedAssetPrefix));
    if (tail.empty() || !EndsWithInsensitive(tail, ".zip")) return false;
    // Require `<tag>/<file>.zip` with no traversal, query smuggling, or control chars.
    const size_t slash = tail.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 >= tail.size())
        return false;
    if (tail.find('/', slash + 1) != std::string::npos) return false;
    if (tail.find("..") != std::string::npos) return false;
    for (unsigned char c : url) {
        if (c <= 0x20 || c >= 0x7F || c == '"' || c == '\'' || c == '\\' ||
            c == '?' || c == '#') {
            return false;
        }
    }
    return true;
}

bool ParseLatestTag(const std::string& json, std::string* out_tag) {
    std::map<std::string, std::string> m;
    if (!ParseSimpleJson(json, m)) return false;
    auto it = m.find("tag_name");
    if (it == m.end() || it->second.empty()) return false;
    *out_tag = it->second;
    return true;
}

bool ParseLatestRelease(const std::string& json, ReleaseInfo* out) {
    if (!out) return false;
    *out = ReleaseInfo{};

    JsonScan c{json.data(), json.data() + json.size()};
    if (!c.eat('{')) return false;

    std::string tag;
    std::vector<RawAsset> assets;
    if (!c.eat('}')) {
        while (true) {
            std::string key;
            if (!ReadJsonString(c, key) || !c.eat(':')) return false;
            if (key == "tag_name" && c.peek('"')) {
                if (!ReadJsonString(c, tag)) return false;
            } else if (key == "assets" && c.peek('[')) {
                c.eat('[');
                if (!c.eat(']')) {
                    while (true) {
                        RawAsset a;
                        if (c.peek('{')) {
                            if (!ParseAssetObject(c, a)) return false;
                            assets.push_back(std::move(a));
                        } else if (!SkipJsonVal(c)) {
                            return false;
                        }
                        if (c.eat(',')) continue;
                        if (!c.eat(']')) return false;
                        break;
                    }
                }
            } else if (!SkipJsonVal(c)) {
                return false;
            }
            if (c.eat(',')) continue;
            if (!c.eat('}')) return false;
            break;
        }
    }
    c.skip_ws();
    if (c.p != c.end || tag.empty()) return false;

    out->tag = tag;
    out->version = StripLeadingV(tag);

    // Pick the Windows x64 ZIP asset whose URL points strictly at this repo.
    for (const auto& a : assets) {
        if (!StartsWithInsensitive(a.name, "ODM-")) continue;
        if (!EndsWithInsensitive(a.name, "-win-x64.zip")) continue;
        if (!IsTrustedReleaseAssetUrl(a.url)) continue;
        out->asset_name = a.name;
        out->download_url = a.url;
        out->sha256 = NormalizeSha256Digest(a.digest);
        out->size = a.size;
        break;
    }
    return true;
}

std::string FindExtractedAppRoot(const std::string& extract_dir) {
    std::error_code ec;
    const fs::path root = fs::u8path(extract_dir);
    if (!fs::is_directory(root, ec)) return {};

    if (fs::is_regular_file(root / "ODM.exe", ec)) {
        return root.u8string();
    }

    // package.ps1 wraps everything inside one top-level folder (ODM-vX.Y.Z-win-x64).
    fs::path only_subdir;
    int subdirs = 0;
    for (const auto& entry : fs::directory_iterator(root, ec)) {
        if (ec) return {};
        if (entry.is_directory(ec)) {
            only_subdir = entry.path();
            ++subdirs;
        }
    }
    if (subdirs == 1 && fs::is_regular_file(only_subdir / "ODM.exe", ec)) {
        return only_subdir.u8string();
    }
    return {};
}

bool VerifyAndExtractUpdateZip(const std::string& zip_path,
                               const std::string& expected_sha256,
                               const std::string& extract_dir,
                               std::string* out_payload_dir,
                               std::string* out_error) {
    if (!expected_sha256.empty()) {
        const auto res = checksum::VerifyFile(zip_path, "sha256:" + expected_sha256);
        if (!res.ok) {
            if (out_error) *out_error = res.error.empty()
                ? "Could not compute update checksum." : res.error;
            return false;
        }
        if (!res.matched) {
            if (out_error) *out_error = "Update checksum mismatch (SHA-256).";
            return false;
        }
    }

#if defined(_WIN32)
    if (!ExtractZipWindows(fs::u8path(zip_path), fs::u8path(extract_dir), out_error)) {
        return false;
    }
#else
    if (out_error) *out_error = "In-app extraction is only supported on Windows.";
    return false;
#endif

    const std::string payload = FindExtractedAppRoot(extract_dir);
    if (payload.empty()) {
        if (out_error) *out_error = "Update archive does not contain ODM.exe.";
        return false;
    }
    if (out_payload_dir) *out_payload_dir = payload;
    return true;
}

void CheckAsync(std::function<void(const ReleaseInfo&)> on_newer) {
    if (!on_newer) return;
    std::thread([on_newer = std::move(on_newer)] {
        if (!DueForCheck()) return;

        CURL* curl = curl_easy_init();
        if (!curl) return;
        ApplyTlsPolicy(curl);
        std::string body;
        curl_easy_setopt(curl, CURLOPT_URL, kApiUrl);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, Collect);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
        curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
        // GitHub answers 403 to a request without a User-Agent.
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "ODM/" ODM_VERSION);
        curl_slist* hdrs = nullptr;
        hdrs = curl_slist_append(hdrs, "Accept: application/vnd.github+json");
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);

        const CURLcode rc = curl_easy_perform(curl);
        curl_easy_cleanup(curl);
        curl_slist_free_all(hdrs);
        if (rc != CURLE_OK) return;

        ReleaseInfo info;
        if (!ParseLatestRelease(body, &info)) return;
        if (!IsNewerVersion(info.tag, ODM_VERSION)) return;

        on_newer(info);
    }).detach();
}

void InstallAsync(ReleaseInfo info,
                  std::function<void(const InstallProgress&)> on_progress,
                  std::function<void()> on_ready_to_quit) {
    bool expected = false;
    if (!g_install_in_progress.compare_exchange_strong(expected, true)) return;

    std::thread([info = std::move(info),
                 on_progress = std::move(on_progress),
                 on_ready_to_quit = std::move(on_ready_to_quit)] {
        auto emit = [&](const std::string& stage, int pct, const std::string& msg) {
            if (on_progress) on_progress({stage, pct, msg});
        };
        auto fail = [&](const std::string& msg, const fs::path& stage_dir) {
            if (!stage_dir.empty()) {
                std::error_code ec;
                fs::remove_all(stage_dir, ec);
            }
            g_install_in_progress.store(false);
            emit("error", -1, msg);
        };

#if !defined(_WIN32)
        fail("In-app updates are only supported on Windows.", {});
        return;
#else
        if (!IsTrustedReleaseAssetUrl(info.download_url)) {
            fail("No downloadable Windows package was found for this release.", {});
            return;
        }
        const std::wstring target_w = ExeDirWide();
        if (target_w.empty()) {
            fail("Could not locate the application directory.", {});
            return;
        }
        const fs::path target_dir(target_w);

        std::error_code ec;
        const fs::path temp_root = fs::temp_directory_path(ec);
        if (ec || temp_root.empty()) {
            fail("Could not locate the temporary directory.", {});
            return;
        }
        const fs::path stage_dir = temp_root /
            ("ODM-Update-" + info.version + "-" + std::to_string(GetCurrentProcessId()));
        fs::remove_all(stage_dir, ec);
        ec.clear();
        fs::create_directories(stage_dir, ec);
        if (ec) {
            fail("Could not prepare staging directory.", {});
            return;
        }

        const fs::path zip_path = stage_dir / L"update.zip";
        const fs::path extract_dir = stage_dir / L"extracted";

        emit("downloading", 0, "Downloading v" + info.version + "...");
        std::string err;
        if (!DownloadUpdateZip(info, zip_path, on_progress, &err)) {
            fail(err.empty() ? "Update download failed." : err, stage_dir);
            return;
        }

        emit("verifying", -1, "Verifying update...");
        std::string payload_utf8;
        if (!VerifyAndExtractUpdateZip(WideToUtf8(zip_path.wstring()),
                                       info.sha256,
                                       WideToUtf8(extract_dir.wstring()),
                                       &payload_utf8, &err)) {
            fail(err.empty() ? "Update package validation failed." : err, stage_dir);
            return;
        }

        emit("restarting", -1, "Installing and restarting...");
        if (!LaunchApplyHelper(stage_dir, fs::u8path(payload_utf8), target_dir, &err)) {
            fail(err.empty() ? "Could not launch update installer." : err, stage_dir);
            return;
        }

        // Helper is running and waiting for our PID to exit. Ask the main
        // thread to perform a clean shutdown so active downloads flush safely.
        if (on_ready_to_quit) on_ready_to_quit();
#endif
    }).detach();
}

std::string ReadBundledExtensionVersion() {
    const std::string dir = ExeDir();
    if (dir.empty()) return {};
    const fs::path manifest = fs::u8path(dir) / "extension" / "manifest.json";
    std::ifstream in(manifest, std::ios::binary);
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    if (text.empty() || text.size() > 64 * 1024) return {};
    std::map<std::string, std::string> m;
    if (!ParseSimpleJson(text, m)) return {};
    auto it = m.find("version");
    if (it == m.end()) return {};
    return VersionParts(it->second).empty() ? std::string() : it->second;
}

}  // namespace updates
}  // namespace odm
