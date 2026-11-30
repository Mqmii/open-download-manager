#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "Downloader.h"   // RequestContext

namespace odm {
namespace mpd {

struct Segment {
    std::string url;
    bool        ranged = false;
    uint64_t    byte_offset = 0;
    uint64_t    byte_length = 0;
};

struct Track {
    std::string          id;
    std::string          mime;
    std::string          codecs;
    uint64_t             bandwidth = 0;
    int                  width = 0;
    int                  height = 0;
    bool                 whole_file = false;  // single-file BaseURL / SegmentBase
    std::string          whole_url;
    std::string          init_url;
    bool                 init_ranged = false;
    uint64_t             init_offset = 0;
    uint64_t             init_length = 0;
    std::vector<Segment> segments;
};

struct ParseResult {
    bool        ok = false;
    bool        is_live = false;
    bool        is_drm = false;
    bool        unsupported = false;   // exotic manifest -> caller may try yt-dlp
    std::string error;
    Track       video;
    bool        has_video = false;
    Track       audio;
    bool        has_audio = false;
};

/// Parse an ISO 8601 duration ("PT1H2M3.5S") into seconds. Returns -1 on error.
double ParseIsoDuration(const std::string& iso);

/// Parse an MPEG-DASH `.mpd` XML document relative to `manifest_url`.
/// Handles VOD manifests using:
///   - <SegmentTemplate> with <SegmentTimeline> ($Time$ / $Number$, `r` repeats)
///   - <SegmentTemplate> with fixed `duration` / `timescale` ($Number$)
///   - <SegmentList> with <SegmentURL> (including byte ranges)
///   - On-Demand single-file <BaseURL> (with or without <SegmentBase>)
/// Rejects live (`type="dynamic"`) and DRM-only (`<ContentProtection>`) streams.
ParseResult Parse(const std::string& xml, const std::string& manifest_url);

/// Fetch an `.mpd` manifest over HTTP(S) using the browser request context
/// (scoped cookies, referrer, User-Agent, validated extra headers).
bool FetchManifest(const std::string& url,
                   const RequestContext& ctx,
                   std::atomic<bool>* cancel,
                   std::string* out_xml,
                   std::string* out_final_url,
                   std::string* out_error);

}  // namespace mpd
}  // namespace odm
