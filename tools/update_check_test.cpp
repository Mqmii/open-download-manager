// Update-check logic: version comparison and reading GitHub's answer.
//
// The network call is not exercised here — what can actually go wrong is
// deciding that a release is newer when it is not (nagging someone who is
// already current, or worse, pointing them at a downgrade), and choking on a
// response shape. Both are pure functions.
//
// Build: enable ODM_BUILD_TESTS in CMake, then `ctest -C Release`.

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include "Checksum.h"
#include "UpdateCheck.h"

#if defined(_WIN32)
  #define WIN32_LEAN_AND_MEAN
  #define NOMINMAX
  #include <windows.h>
#endif

namespace {

int g_failures = 0;

void Check(const std::string& what, bool ok) {
    std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

void Newer(const char* tag, const char* current, bool expected) {
    const bool got = odm::updates::IsNewerVersion(tag, current);
    Check(std::string(tag) + " over " + current + " -> " +
              (expected ? "newer" : "not newer"),
          got == expected);
}

}  // namespace

int main() {
    std::printf("version comparison\n");
    Newer("v0.2.4", "0.2.3", true);
    Newer("v0.3.0", "0.2.9", true);
    Newer("v1.0.0", "0.9.9", true);
    Newer("v0.2.4.1", "0.2.4", true);      // a re-tag with a fourth component
    Newer("0.2.4",  "0.2.3", true);        // tag without the 'v'

    std::printf("same version is not an update\n");
    Newer("v0.2.3", "0.2.3", false);
    Newer("v0.2.3", "v0.2.3", false);
    Newer("v0.2",   "0.2.0", false);       // 0.2 and 0.2.0 are one version
    Newer("v0.2.0", "0.2",   false);

    std::printf("never point at a downgrade\n");
    Newer("v0.2.2", "0.2.3", false);
    Newer("v0.2.9", "0.3.0", false);
    Newer("v0.9.9", "1.0.0", false);
    Newer("v0.2.4", "0.2.4.1", false);

    std::printf("numbers, not text\n");
    Newer("v0.2.10", "0.2.9", true);       // 10 > 9, though "10" < "9" sorted
    Newer("v0.2.9",  "0.2.10", false);

    std::printf("anything unparsable stays quiet\n");
    for (const char* tag : {"", "v", "nightly", "v0.2.4-rc1", "latest",
                            "v0.2.", "v..2", "v0.2.x", "release-2024"}) {
        Check(std::string("tag \"") + tag + "\" -> no notice",
              !odm::updates::IsNewerVersion(tag, "0.2.3"));
    }
    Check("unparsable current version -> no notice",
          !odm::updates::IsNewerVersion("v0.2.4", "dev"));

    std::printf("reading GitHub's answer\n");
    {
        // Trimmed to the shape that matters: a nested object and an array of
        // objects on either side of the field we want.
        const std::string body = R"({
            "url": "https://api.github.com/repos/x/y/releases/1",
            "author": {"login": "Mqmii", "id": 1},
            "tag_name": "v0.2.4",
            "draft": false,
            "prerelease": false,
            "assets": [{"name": "ODM-v0.2.4-win-x64.zip", "size": 49500000}],
            "body": "## Notes\nline two \"quoted\"\n"
        })";
        std::string tag;
        Check("tag_name is picked out of a full release object",
              odm::updates::ParseLatestTag(body, &tag) && tag == "v0.2.4");
    }
    {
        std::string tag;
        Check("a rate-limit reply yields no tag",
              !odm::updates::ParseLatestTag(
                  R"({"message":"API rate limit exceeded"})", &tag));
    }
    {
        std::string tag;
        Check("an empty tag_name is refused",
              !odm::updates::ParseLatestTag(R"({"tag_name":""})", &tag));
    }
    for (const char* body : {"", "not json", "[]", "{\"tag_name\":", "null"}) {
        std::string tag;
        Check(std::string("malformed body \"") + body + "\" -> no tag",
              !odm::updates::ParseLatestTag(body, &tag));
    }

    std::printf("the page we send people to\n");
    {
        const std::string url = odm::updates::kReleasesUrl;
        Check("is https", url.rfind("https://", 0) == 0);
        Check("is on github.com",
              url.rfind("https://github.com/", 0) == 0);
        Check("points at this repository's releases",
              url.find("/Mqmii/open-download-manager/releases") !=
                  std::string::npos);
    }

    std::printf("trusted release asset URL gate\n");
    {
        Check("accepts official win-x64 release zip",
              odm::updates::IsTrustedReleaseAssetUrl(
                  "https://github.com/Mqmii/open-download-manager/releases/download/v0.4.2/ODM-v0.4.2-win-x64.zip"));
        Check("rejects http downgrade",
              !odm::updates::IsTrustedReleaseAssetUrl(
                  "http://github.com/Mqmii/open-download-manager/releases/download/v0.4.2/ODM-v0.4.2-win-x64.zip"));
        Check("rejects foreign host",
              !odm::updates::IsTrustedReleaseAssetUrl(
                  "https://evil.example/Mqmii/open-download-manager/releases/download/v0.4.2/ODM-v0.4.2-win-x64.zip"));
        Check("rejects other repo on github.com",
              !odm::updates::IsTrustedReleaseAssetUrl(
                  "https://github.com/attacker/repo/releases/download/v0.4.2/ODM-v0.4.2-win-x64.zip"));
        Check("rejects path traversal",
              !odm::updates::IsTrustedReleaseAssetUrl(
                  "https://github.com/Mqmii/open-download-manager/releases/download/../other/ODM.zip"));
        Check("rejects query/quotes/non-zip",
              !odm::updates::IsTrustedReleaseAssetUrl(
                  "https://github.com/Mqmii/open-download-manager/releases/download/v0.4.2/ODM.exe") &&
              !odm::updates::IsTrustedReleaseAssetUrl(
                  "https://github.com/Mqmii/open-download-manager/releases/download/v0.4.2/ODM.zip?x=1"));
    }

    std::printf("parsing full release metadata & assets\n");
    {
        const std::string body = R"({
            "tag_name": "v0.4.2",
            "assets": [
                {
                    "name": "SHA256SUMS.txt",
                    "size": 120,
                    "browser_download_url": "https://github.com/Mqmii/open-download-manager/releases/download/v0.4.2/SHA256SUMS.txt"
                },
                {
                    "name": "ODM-v0.4.2-win-x64.zip",
                    "size": 49686755,
                    "digest": "sha256:5DD1FA0612E5A681390698872E283F386CA0AD2B9281C681D2A4D79032DE9103",
                    "browser_download_url": "https://github.com/Mqmii/open-download-manager/releases/download/v0.4.2/ODM-v0.4.2-win-x64.zip"
                }
            ]
        })";
        odm::updates::ReleaseInfo info;
        Check("ParseLatestRelease extracts tag, version, asset URL, size, and normalized sha256",
              odm::updates::ParseLatestRelease(body, &info) &&
              info.tag == "v0.4.2" &&
              info.version == "0.4.2" &&
              info.asset_name == "ODM-v0.4.2-win-x64.zip" &&
              info.size == 49686755ULL &&
              info.sha256 == "5dd1fa0612e5a681390698872e283f386ca0ad2b9281c681d2a4d79032de9103" &&
              info.download_url == "https://github.com/Mqmii/open-download-manager/releases/download/v0.4.2/ODM-v0.4.2-win-x64.zip");
    }
    {
        // Untrusted asset URL must be ignored even if tag parses cleanly.
        const std::string body = R"({
            "tag_name": "v0.4.2",
            "assets": [{
                "name": "ODM-v0.4.2-win-x64.zip",
                "size": 1000,
                "browser_download_url": "https://evil.example/ODM-v0.4.2-win-x64.zip"
            }]
        })";
        odm::updates::ReleaseInfo info;
        Check("ParseLatestRelease refuses untrusted asset download URL",
              odm::updates::ParseLatestRelease(body, &info) &&
              info.version == "0.4.2" &&
              info.download_url.empty());
    }

#if defined(_WIN32)
    std::printf("archive verification and extraction\n");
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path base = fs::temp_directory_path(ec) /
            ("odm_update_test_" + std::to_string(GetCurrentProcessId()));
        fs::remove_all(base, ec);
        const fs::path src = base / "src" / "ODM-v0.4.2-win-x64";
        fs::create_directories(src / "extension", ec);
        {
            std::ofstream f(src / "ODM.exe", std::ios::binary);
            f << "MZ-fake-odm-binary";
        }
        {
            std::ofstream f(src / "extension" / "manifest.json", std::ios::binary);
            f << "{\"version\":\"0.4.2\"}";
        }

        // Pack a real ZIP using Windows built-in tar.exe (same tool family).
        const fs::path zip = base / "update.zip";
        const std::string pack_cmd =
            "tar.exe -a -c -f \"" + zip.string() + "\" -C \"" +
            (base / "src").string() + "\" ODM-v0.4.2-win-x64";
        const int rc = std::system(pack_cmd.c_str());
        std::string zip_hash;
        const bool hashed = (rc == 0) &&
            odm::checksum::ComputeFileHash(zip.string(), odm::checksum::Algorithm::SHA256, &zip_hash);
        Check("created test release zip and computed its SHA-256", hashed && zip_hash.size() == 64);

        if (hashed) {
            std::string payload, err;
            const fs::path ex_bad = base / "extract_bad";
            std::string wrong_hash = zip_hash;
            wrong_hash[0] = (wrong_hash[0] == 'a') ? 'b' : 'a';
            Check("tampered/mismatched SHA-256 is rejected before extraction",
                  !odm::updates::VerifyAndExtractUpdateZip(
                      zip.string(), wrong_hash, ex_bad.string(), &payload, &err) &&
                  !fs::exists(ex_bad / "ODM-v0.4.2-win-x64" / "ODM.exe", ec));

            const fs::path ex_ok = base / "extract_ok";
            payload.clear(); err.clear();
            Check("valid SHA-256 extracts and locates nested ODM.exe + extension",
                  odm::updates::VerifyAndExtractUpdateZip(
                      zip.string(), zip_hash, ex_ok.string(), &payload, &err) &&
                  !payload.empty() &&
                  fs::exists(fs::u8path(payload) / "ODM.exe", ec) &&
                  fs::exists(fs::u8path(payload) / "extension" / "manifest.json", ec));
        }

        // FindExtractedAppRoot rejects a folder without ODM.exe.
        const fs::path no_exe = base / "no_exe";
        fs::create_directories(no_exe / "sub", ec);
        Check("FindExtractedAppRoot rejects archive missing ODM.exe",
              odm::updates::FindExtractedAppRoot(no_exe.string()).empty());

        fs::remove_all(base, ec);
    }
#endif

    std::printf("\n%s (%d failing checks)\n",
                g_failures ? "FAILED" : "ALL CHECKS PASSED", g_failures);
    return g_failures ? 1 : 0;
}
