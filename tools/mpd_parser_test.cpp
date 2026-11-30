// Tests for the MPEG-DASH .mpd parser and end-to-end segmented download via
// HlsDownloader::StartPreParsed against a loopback HTTP server (no network).
//
// Build: enable ODM_BUILD_TESTS in CMake, then `ctest -C Release`.

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "HlsDownloader.h"
#include "MpdParser.h"

#if defined(_WIN32)
  #define WIN32_LEAN_AND_MEAN
  #define NOMINMAX
  #include <winsock2.h>
  #include <ws2tcpip.h>
#endif

namespace {

int g_failures = 0;

void Check(const std::string& what, bool ok, const std::string& detail = {}) {
    std::printf("  [%s] %s%s%s\n", ok ? "PASS" : "FAIL", what.c_str(),
                detail.empty() ? "" : "  (", detail.empty() ? "" : (detail + ")").c_str());
    if (!ok) ++g_failures;
}

#if defined(_WIN32)
class LoopbackServer {
public:
    std::map<std::string, std::string> routes;

    bool Start() {
        WSADATA wd{};
        WSAStartup(MAKEWORD(2, 2), &wd);
        sock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock_ == INVALID_SOCKET) return false;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(sock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
            return false;
        int len = sizeof(addr);
        getsockname(sock_, reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ntohs(addr.sin_port);
        if (listen(sock_, 16) != 0) return false;
        th_ = std::thread([this] { Serve(); });
        return true;
    }

    uint16_t Port() const { return port_; }

    void Stop() {
        stop_ = true;
        if (sock_ != INVALID_SOCKET) {
            closesocket(sock_);
            sock_ = INVALID_SOCKET;
        }
        if (th_.joinable()) th_.join();
    }

    ~LoopbackServer() { Stop(); }

private:
    void Serve() {
        while (!stop_) {
            SOCKET c = accept(sock_, nullptr, nullptr);
            if (c == INVALID_SOCKET) break;
            std::thread([this, c] {
                char buf[4096];
                int n = recv(c, buf, sizeof(buf) - 1, 0);
                if (n > 0) {
                    buf[n] = '\0';
                    std::string req(buf, static_cast<size_t>(n));
                    std::string path;
                    size_t sp1 = req.find(' ');
                    if (sp1 != std::string::npos) {
                        size_t sp2 = req.find(' ', sp1 + 1);
                        if (sp2 != std::string::npos)
                            path = req.substr(sp1 + 1, sp2 - sp1 - 1);
                    }
                    auto it = routes.find(path);
                    std::string resp;
                    if (it != routes.end()) {
                        resp = "HTTP/1.1 200 OK\r\nContent-Length: " +
                               std::to_string(it->second.size()) +
                               "\r\nConnection: close\r\n\r\n" + it->second;
                    } else {
                        resp = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                    }
                    send(c, resp.data(), static_cast<int>(resp.size()), 0);
                }
                closesocket(c);
            }).detach();
        }
    }

    SOCKET sock_ = INVALID_SOCKET;
    uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread th_;
};
#endif

}  // namespace

int main() {
    std::printf("ISO 8601 duration parsing\n");
    Check("PT1H2M3.5S -> 3723.5",
          std::fabs(odm::mpd::ParseIsoDuration("PT1H2M3.5S") - 3723.5) < 1e-4);
    Check("PT596.48S -> 596.48",
          std::fabs(odm::mpd::ParseIsoDuration("PT596.48S") - 596.48) < 1e-4);
    Check("P1DT0H0M10S -> 86410",
          std::fabs(odm::mpd::ParseIsoDuration("P1DT0H0M10S") - 86410.0) < 1e-4);
    Check("invalid duration -> -1",
          odm::mpd::ParseIsoDuration("not-a-duration") < 0 &&
          odm::mpd::ParseIsoDuration("") < 0);

    std::printf("SegmentTemplate + SegmentTimeline ($Time$, $Number%%05d$, repeats, BaseURL)\n");
    {
        const std::string xml = R"(<?xml version="1.0" encoding="UTF-8"?>
        <MPD type="static" mediaPresentationDuration="PT20S">
          <BaseURL>https://cdn.example.com/media/</BaseURL>
          <Period>
            <AdaptationSet mimeType="text/vtt" contentType="text">
              <Representation id="sub" bandwidth="1000"><BaseURL>subs.vtt</BaseURL></Representation>
            </AdaptationSet>
            <AdaptationSet mimeType="video/mp4" contentType="video">
              <SegmentTemplate timescale="1000" initialization="$RepresentationID$/init.mp4"
                               media="$RepresentationID$/seg-$Time$-$Number%05d$.m4s" startNumber="1">
                <SegmentTimeline>
                  <S t="0" d="4000" r="2"/>
                  <S d="4000" r="-1"/>
                </SegmentTimeline>
              </SegmentTemplate>
              <Representation id="v720" width="1280" height="720" bandwidth="2000000"/>
              <Representation id="v1080" width="1920" height="1080" bandwidth="5000000"/>
            </AdaptationSet>
            <AdaptationSet mimeType="audio/mp4" contentType="audio">
              <SegmentTemplate timescale="1000" initialization="audio/init.mp4"
                               media="audio/seg-$Number$.m4s" startNumber="1" duration="5000"/>
              <Representation id="a64" bandwidth="64000"/>
              <Representation id="a128" bandwidth="128000"/>
            </AdaptationSet>
          </Period>
        </MPD>)";

        const auto res = odm::mpd::Parse(xml, "https://origin.example.com/watch/manifest.mpd");
        Check("parse succeeds", res.ok && res.has_video && res.has_audio, res.error);
        Check("picks highest video resolution (1080p)", res.video.id == "v1080" && res.video.height == 1080);
        Check("resolves video init URL against BaseURL",
              res.video.init_url == "https://cdn.example.com/media/v1080/init.mp4",
              res.video.init_url);
        Check("expands SegmentTimeline repeats + r=-1 to 5 video segments",
              res.video.segments.size() == 5,
              std::to_string(res.video.segments.size()));
        Check("formats $Time$ and $Number%05d$ accurately",
              res.video.segments.size() == 5 &&
              res.video.segments[0].url == "https://cdn.example.com/media/v1080/seg-0-00001.m4s" &&
              res.video.segments[4].url == "https://cdn.example.com/media/v1080/seg-16000-00005.m4s",
              res.video.segments.empty() ? "" : res.video.segments.back().url);
        Check("picks highest audio bandwidth (a128) and fixed-duration count (4 segments)",
              res.audio.id == "a128" && res.audio.segments.size() == 4 &&
              res.audio.segments[3].url == "https://cdn.example.com/media/audio/seg-4.m4s",
              std::to_string(res.audio.segments.size()));
    }

    std::printf("SegmentList with byte ranges\n");
    {
        const std::string xml = R"(<MPD type="static" mediaPresentationDuration="PT8S">
          <Period>
            <AdaptationSet mimeType="video/mp4">
              <Representation id="v1" width="640" height="360" bandwidth="800000">
                <BaseURL>track.mp4</BaseURL>
                <SegmentList>
                  <Initialization range="0-799"/>
                  <SegmentURL mediaRange="800-1599"/>
                  <SegmentURL media="part2.m4s" mediaRange="0-999"/>
                </SegmentList>
              </Representation>
            </AdaptationSet>
          </Period>
        </MPD>)";
        const auto res = odm::mpd::Parse(xml, "https://cdn.example.com/v/stream.mpd");
        Check("SegmentList parses init + ranged segments",
              res.ok && res.has_video && !res.has_audio &&
              res.video.init_url == "https://cdn.example.com/v/track.mp4" &&
              res.video.init_ranged && res.video.init_offset == 0 && res.video.init_length == 800 &&
              res.video.segments.size() == 2 &&
              res.video.segments[0].ranged && res.video.segments[0].byte_offset == 800 &&
              res.video.segments[0].byte_length == 800 &&
              res.video.segments[1].url == "https://cdn.example.com/v/part2.m4s");
    }

    std::printf("On-Demand single-file BaseURL + SegmentBase\n");
    {
        const std::string xml = R"(<MPD type="static" mediaPresentationDuration="PT30S">
          <Period>
            <AdaptationSet mimeType="video/mp4">
              <Representation id="v" width="1920" height="1080" bandwidth="4000000">
                <BaseURL>video_1080.mp4</BaseURL>
                <SegmentBase indexRange="700-1200"><Initialization range="0-699"/></SegmentBase>
              </Representation>
            </AdaptationSet>
            <AdaptationSet mimeType="audio/mp4">
              <Representation id="a" bandwidth="128000">
                <BaseURL>audio_128.m4a</BaseURL>
                <SegmentBase indexRange="600-900"/>
              </Representation>
            </AdaptationSet>
          </Period>
        </MPD>)";
        const auto res = odm::mpd::Parse(xml, "https://cdn.example.com/vod/movie.mpd");
        Check("whole-file On-Demand profile resolves video + audio BaseURLs",
              res.ok && res.video.whole_file && res.audio.whole_file &&
              res.video.whole_url == "https://cdn.example.com/vod/video_1080.mp4" &&
              res.audio.whole_url == "https://cdn.example.com/vod/audio_128.m4a");
    }

    std::printf("DRM, Live, and Multi-Period gates\n");
    {
        const std::string drm_xml = R"(<MPD type="static" mediaPresentationDuration="PT10S">
          <Period>
            <AdaptationSet mimeType="video/mp4">
              <ContentProtection schemeIdUri="urn:mpeg:dash:mp4protection:2011" value="cenc"/>
              <Representation id="v" width="1280" height="720" bandwidth="1000000">
                <BaseURL>enc.mp4</BaseURL>
              </Representation>
            </AdaptationSet>
          </Period>
        </MPD>)";
        const auto res = odm::mpd::Parse(drm_xml, "https://cdn.example.com/drm.mpd");
        Check("DRM-only manifest is rejected with is_drm=true",
              !res.ok && res.is_drm && !res.unsupported);
    }
    {
        const std::string live_xml = R"(<MPD type="dynamic">
          <Period><AdaptationSet mimeType="video/mp4"><Representation id="v" bandwidth="1000"><BaseURL>a.mp4</BaseURL></Representation></AdaptationSet></Period>
        </MPD>)";
        const auto res = odm::mpd::Parse(live_xml, "https://cdn.example.com/live.mpd");
        Check("live dynamic manifest is rejected with is_live=true",
              !res.ok && res.is_live && !res.unsupported);
    }
    {
        const std::string multi_xml = R"(<MPD type="static" mediaPresentationDuration="PT20S">
          <Period id="1"><AdaptationSet mimeType="video/mp4"><Representation id="v" bandwidth="1000"><BaseURL>p1.mp4</BaseURL></Representation></AdaptationSet></Period>
          <Period id="2"><AdaptationSet mimeType="video/mp4"><Representation id="v" bandwidth="1000"><BaseURL>p2.mp4</BaseURL></Representation></AdaptationSet></Period>
        </MPD>)";
        const auto res = odm::mpd::Parse(multi_xml, "https://cdn.example.com/multi.mpd");
        Check("multi-period manifest sets unsupported=true for yt-dlp fallback",
              !res.ok && res.unsupported && !res.is_drm && !res.is_live);
    }

#if defined(_WIN32)
    std::printf("end-to-end loopback FetchManifest -> Parse -> HlsDownloader::StartPreParsed\n");
    {
        LoopbackServer srv;
        srv.routes["/vod/manifest.mpd"] = R"(<?xml version="1.0"?>
        <MPD type="static" mediaPresentationDuration="PT6S">
          <Period>
            <AdaptationSet mimeType="video/mp4">
              <SegmentTemplate timescale="1000" duration="2000" startNumber="1"
                               initialization="init.mp4" media="seg_$Number$.m4s"/>
              <Representation id="1" width="1280" height="720" bandwidth="2500000"/>
            </AdaptationSet>
          </Period>
        </MPD>)";
        srv.routes["/vod/init.mp4"]  = "INIT_HDR_BYTES|";
        srv.routes["/vod/seg_1.m4s"] = "SEG_ONE_DATA|";
        srv.routes["/vod/seg_2.m4s"] = "SEG_TWO_DATA|";
        srv.routes["/vod/seg_3.m4s"] = "SEG_THREE_DATA";

        Check("loopback HTTP server started", srv.Start());
        const std::string url = "http://127.0.0.1:" + std::to_string(srv.Port()) + "/vod/manifest.mpd";
        std::string xml, final_url, err;
        std::atomic<bool> cancel{false};
        const bool fetched = odm::mpd::FetchManifest(url, odm::RequestContext{}, &cancel, &xml, &final_url, &err);
        Check("FetchManifest succeeds over loopback", fetched, err);

        const auto parsed = odm::mpd::Parse(xml, final_url);
        Check("Parse yields 1 init + 3 segments",
              parsed.ok && parsed.video.segments.size() == 3);

        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path tmp = fs::temp_directory_path(ec) /
            ("odm_mpd_e2e_" + std::to_string(GetCurrentProcessId()));
        fs::remove_all(tmp, ec);
        fs::create_directories(tmp, ec);
        const fs::path out_file = tmp / "sample.mp4";

        odm::HlsDownloader::TrackSpec vspec;
        vspec.identity_url = url + "#v:" + parsed.video.id;
        vspec.init_url = parsed.video.init_url;
        vspec.is_fmp4 = true;
        for (size_t i = 0; i < parsed.video.segments.size(); ++i) {
            odm::HlsDownloader::Segment s;
            s.url = parsed.video.segments[i].url;
            s.seq = i;
            vspec.segments.push_back(std::move(s));
        }

        odm::HlsDownloader dl;
        dl.SetPartCount(2);
        dl.StartPreParsed(url, std::move(vspec), odm::HlsDownloader::TrackSpec{},
                          out_file.u8string(), "mpd-e2e");
        const auto res = dl.WaitForCompletion();
        std::string got;
        if (res.status == odm::DownloadStatus::Completed) {
            std::ifstream in(out_file, std::ios::binary);
            got.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        }
        const std::string want = "INIT_HDR_BYTES|SEG_ONE_DATA|SEG_TWO_DATA|SEG_THREE_DATA";
        Check("StartPreParsed downloads and concatenates init + all segments cleanly",
              res.status == odm::DownloadStatus::Completed && got == want,
              res.error_message.empty() ? ("bytes=" + std::to_string(got.size())) : res.error_message);

        fs::remove_all(tmp, ec);
        srv.Stop();
    }
#endif

    std::printf("\n%s (%d failing checks)\n",
                g_failures ? "FAILED" : "ALL CHECKS PASSED", g_failures);
    return g_failures ? 1 : 0;
}
