#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace odm {
namespace updates {

/// Fallback page opened in the browser if a user prefers manual download.
/// Hard-coded on purpose: nothing the network answers ever reaches
/// ShellExecute, so a compromised API response cannot launch an arbitrary URL.
extern const char* const kReleasesUrl;

/// Metadata extracted from GitHub's "releases/latest" JSON response.
struct ReleaseInfo {
    std::string tag;           // e.g. "v0.4.2"
    std::string version;       // bare version e.g. "0.4.2"
    std::string asset_name;    // e.g. "ODM-v0.4.2-win-x64.zip"
    std::string download_url;  // verified github.com release asset URL
    std::string sha256;        // lowercase 64-hex from asset digest (optional)
    uint64_t    size = 0;      // expected asset size in bytes
};

/// Progress stages reported while installing an update in-app.
struct InstallProgress {
    std::string stage;         // "downloading", "verifying", "extracting",
                               // "restarting", "error"
    int         percent = -1;  // 0..100 during download, -1 otherwise
    std::string message;       // human-readable status or error detail
};

/// Is `tag` a release newer than `current`?
///
/// `tag` is a GitHub tag ("v0.2.4"), `current` is ODM_VERSION ("0.2.3"); the
/// leading 'v' is optional on both. Compares the numeric components, so a
/// build running ahead of the newest release (0.3.0 against v0.2.4) is not
/// told to downgrade, and a re-tag with more components (v0.2.4.1) still
/// registers. Anything unparsable answers false: a notice we cannot justify
/// is worse than no notice.
bool IsNewerVersion(const std::string& tag, const std::string& current);

/// True only for an HTTPS asset URL belonging to this repository's GitHub
/// releases, with no traversal or control characters.
bool IsTrustedReleaseAssetUrl(const std::string& url);

/// Pull the tag name out of a GitHub "releases/latest" response.
/// Returns false when the body isn't what we expect.
bool ParseLatestTag(const std::string& json, std::string* out_tag);

/// Pull the release tag and Windows x64 ZIP asset metadata out of a GitHub
/// "releases/latest" response. Returns false when malformed or missing tag.
bool ParseLatestRelease(const std::string& json, ReleaseInfo* out);

/// Locate the folder containing ODM.exe inside an extracted release archive
/// (either the root itself or its single top-level directory).
std::string FindExtractedAppRoot(const std::string& extract_dir);

/// Verify `zip_path` against `expected_sha256` (when non-empty), extract it
/// into `extract_dir`, and return the validated folder containing ODM.exe.
bool VerifyAndExtractUpdateZip(const std::string& zip_path,
                               const std::string& expected_sha256,
                               const std::string& extract_dir,
                               std::string* out_payload_dir,
                               std::string* out_error);

/// Ask GitHub whether a newer release exists, off-thread, and call `on_newer`
/// with the parsed release metadata if one does.
///
/// Silent about everything else: no network, a rate-limited API, a malformed
/// answer and "already up to date" all look the same from outside, because
/// none of them is something to interrupt someone's downloads over. Checked
/// at most once a day — the stamp file next to the executable is written
/// before the request, so a machine that cannot reach GitHub does not retry
/// on every launch.
///
/// `on_newer` runs on the worker thread; marshal to the UI yourself.
void CheckAsync(std::function<void(const ReleaseInfo& info)> on_newer);

/// Download, verify, extract, and stage an in-app update on a background
/// thread. Calls `on_progress` as stages advance, and calls `on_ready_to_quit`
/// ONLY after the detached updater helper has been launched cleanly and is
/// waiting for this process to exit so it can swap files and relaunch ODM.
void InstallAsync(ReleaseInfo info,
                  std::function<void(const InstallProgress&)> on_progress,
                  std::function<void()> on_ready_to_quit);

/// Read the version field from `<exe_dir>/extension/manifest.json` so the
/// bridge can advertise the extension version currently on disk. Returns empty
/// string if the file is absent or unreadable.
std::string ReadBundledExtensionVersion();

}  // namespace updates
}  // namespace odm
