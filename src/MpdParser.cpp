#include "MpdParser.h"

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <sstream>

namespace odm {
namespace mpd {

namespace {

constexpr size_t kMaxManifestBytes = 8 * 1024 * 1024;
constexpr size_t kMaxXmlNodes      = 100000;
constexpr int    kMaxXmlDepth      = 32;
constexpr size_t kMaxSegments      = 50000;

std::string Trim(const std::string& s) {
    const char* ws = " \t\r\n";
    const size_t a = s.find_first_not_of(ws);
    if (a == std::string::npos) return {};
    const size_t b = s.find_last_not_of(ws);
    return s.substr(a, b - a + 1);
}

std::string ToLower(std::string s) {
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string StripNs(const std::string& name) {
    const size_t colon = name.rfind(':');
    return colon == std::string::npos ? name : name.substr(colon + 1);
}

std::string DecodeEntities(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') { out.push_back(s[i]); continue; }
        const size_t semi = s.find(';', i + 1);
        if (semi == std::string::npos || semi - i > 12) {
            out.push_back('&');
            continue;
        }
        const std::string ent = s.substr(i + 1, semi - i - 1);
        if (ent == "amp")       out.push_back('&');
        else if (ent == "lt")   out.push_back('<');
        else if (ent == "gt")   out.push_back('>');
        else if (ent == "quot") out.push_back('"');
        else if (ent == "apos") out.push_back('\'');
        else if (!ent.empty() && ent[0] == '#') {
            unsigned long cp = 0;
            if (ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X'))
                cp = std::strtoul(ent.c_str() + 2, nullptr, 16);
            else
                cp = std::strtoul(ent.c_str() + 1, nullptr, 10);
            if (cp > 0 && cp < 0x80) {
                out.push_back(static_cast<char>(cp));
            } else if (cp >= 0x80 && cp < 0x800) {
                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else if (cp >= 0x800 && cp < 0x10000) {
                out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
        } else {
            out.append(s, i, semi - i + 1);
        }
        i = semi;
    }
    return out;
}

// RFC 3986 relative URL resolution (preserving query string on `rel`).
std::string ResolveUrl(const std::string& base_in, const std::string& rel_in) {
    const std::string rel = Trim(rel_in);
    if (rel.empty()) return base_in;
    if (rel.rfind("http://", 0) == 0 || rel.rfind("https://", 0) == 0)
        return rel;

    std::string base = base_in;
    const size_t q = base.find_first_of("?#");
    if (q != std::string::npos) base = base.substr(0, q);

    const size_t scheme_end = base.find("://");
    const std::string scheme =
        scheme_end == std::string::npos ? "https" : base.substr(0, scheme_end);
    if (rel.rfind("//", 0) == 0) return scheme + ":" + rel;

    const size_t auth_begin = scheme_end == std::string::npos ? 0 : scheme_end + 3;
    size_t path_begin = base.find('/', auth_begin);
    if (path_begin == std::string::npos) path_begin = base.size();
    const std::string authority = base.substr(0, path_begin);
    if (!rel.empty() && rel[0] == '/') return authority + rel;

    // Separate rel's path from its query/fragment before normalizing dot segments.
    std::string rel_path = rel;
    std::string rel_tail;
    const size_t rq = rel.find_first_of("?#");
    if (rq != std::string::npos) {
        rel_path = rel.substr(0, rq);
        rel_tail = rel.substr(rq);
    }

    const std::string base_path = base.substr(path_begin);
    const size_t slash = base_path.find_last_of('/');
    const std::string base_dir =
        slash == std::string::npos ? "/" : base_path.substr(0, slash + 1);
    const std::string merged = base_dir + rel_path;
    const bool trailing_slash = !merged.empty() && merged.back() == '/';

    std::vector<std::string> segs;
    size_t i = 0;
    while (i < merged.size()) {
        const size_t j = merged.find('/', i);
        const std::string seg =
            merged.substr(i, (j == std::string::npos ? merged.size() : j) - i);
        if (seg == "..") { if (!segs.empty()) segs.pop_back(); }
        else if (!seg.empty() && seg != ".") segs.push_back(seg);
        i = j == std::string::npos ? merged.size() : j + 1;
    }
    std::string path;
    for (const auto& s : segs) { path += '/'; path += s; }
    if (path.empty()) path = "/";
    else if (trailing_slash) path += '/';
    return authority + path + rel_tail;
}

// --- Minimal zero-dependency XML tree --------------------------------------

struct XmlNode {
    std::string                        tag;
    std::map<std::string, std::string> attrs;
    std::string                        text;
    std::vector<std::unique_ptr<XmlNode>> children;

    std::string Attr(const std::string& key, const std::string& def = {}) const {
        auto it = attrs.find(key);
        return it == attrs.end() ? def : it->second;
    }

    const XmlNode* FirstChild(const std::string& name) const {
        for (const auto& ch : children) {
            if (ch->tag == name) return ch.get();
        }
        return nullptr;
    }

    std::vector<const XmlNode*> Children(const std::string& name) const {
        std::vector<const XmlNode*> out;
        for (const auto& ch : children) {
            if (ch->tag == name) out.push_back(ch.get());
        }
        return out;
    }
};

struct XmlParser {
    const char* p;
    const char* end;
    size_t      nodes = 0;

    void skip_ws() {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    }

    bool starts_with(const char* lit) const {
        const size_t n = std::strlen(lit);
        return static_cast<size_t>(end - p) >= n && std::memcmp(p, lit, n) == 0;
    }

    bool skip_misc() {
        while (p < end) {
            skip_ws();
            if (starts_with("<!--")) {
                p += 4;
                while (p < end && !starts_with("-->")) ++p;
                if (!starts_with("-->")) return false;
                p += 3;
            } else if (starts_with("<?")) {
                p += 2;
                while (p < end && !starts_with("?>")) ++p;
                if (!starts_with("?>")) return false;
                p += 2;
            } else if (starts_with("<!DOCTYPE")) {
                p += 9;
                int bracket = 0;
                while (p < end) {
                    if (*p == '[') ++bracket;
                    else if (*p == ']') --bracket;
                    else if (*p == '>' && bracket <= 0) { ++p; break; }
                    ++p;
                }
            } else {
                break;
            }
        }
        return true;
    }

    std::string read_name() {
        const char* start = p;
        while (p < end) {
            const unsigned char c = static_cast<unsigned char>(*p);
            if (std::isalnum(c) || c == '_' || c == '-' || c == ':' || c == '.') ++p;
            else break;
        }
        return std::string(start, static_cast<size_t>(p - start));
    }

    std::unique_ptr<XmlNode> parse_element(int depth) {
        if (depth > kMaxXmlDepth || ++nodes > kMaxXmlNodes) return nullptr;
        if (p >= end || *p != '<') return nullptr;
        ++p;
        const std::string raw_tag = read_name();
        if (raw_tag.empty()) return nullptr;

        auto node = std::make_unique<XmlNode>();
        node->tag = StripNs(raw_tag);

        // Attributes.
        while (p < end) {
            skip_ws();
            if (p >= end) return nullptr;
            if (*p == '>' || starts_with("/>")) break;
            const std::string raw_k = read_name();
            if (raw_k.empty()) return nullptr;
            skip_ws();
            if (p >= end || *p != '=') return nullptr;
            ++p;
            skip_ws();
            if (p >= end || (*p != '"' && *p != '\'')) return nullptr;
            const char q = *p++;
            const char* vstart = p;
            while (p < end && *p != q) ++p;
            if (p >= end) return nullptr;
            const std::string val(vstart, static_cast<size_t>(p - vstart));
            ++p;
            node->attrs[StripNs(raw_k)] = DecodeEntities(val);
        }

        if (starts_with("/>")) {
            p += 2;
            return node;
        }
        if (p >= end || *p != '>') return nullptr;
        ++p;

        // Children and text content.
        while (p < end) {
            if (starts_with("<!--")) {
                p += 4;
                while (p < end && !starts_with("-->")) ++p;
                if (!starts_with("-->")) return nullptr;
                p += 3;
            } else if (starts_with("<![CDATA[")) {
                p += 9;
                const char* cstart = p;
                while (p < end && !starts_with("]]>")) ++p;
                if (!starts_with("]]>")) return nullptr;
                node->text.append(cstart, static_cast<size_t>(p - cstart));
                p += 3;
            } else if (starts_with("<?")) {
                p += 2;
                while (p < end && !starts_with("?>")) ++p;
                if (!starts_with("?>")) return nullptr;
                p += 2;
            } else if (starts_with("</")) {
                p += 2;
                const std::string close_tag = StripNs(read_name());
                skip_ws();
                if (p >= end || *p != '>') return nullptr;
                ++p;
                if (close_tag != node->tag) return nullptr;
                return node;
            } else if (*p == '<') {
                auto ch = parse_element(depth + 1);
                if (!ch) return nullptr;
                node->children.push_back(std::move(ch));
            } else {
                const char* tstart = p;
                while (p < end && *p != '<') ++p;
                node->text += DecodeEntities(
                    std::string(tstart, static_cast<size_t>(p - tstart)));
            }
        }
        return nullptr;
    }
};

std::unique_ptr<XmlNode> ParseXml(const std::string& xml) {
    const char* data = xml.data();
    size_t len = xml.size();
    // Strip UTF-8 BOM if present.
    if (len >= 3 &&
        static_cast<unsigned char>(data[0]) == 0xEF &&
        static_cast<unsigned char>(data[1]) == 0xBB &&
        static_cast<unsigned char>(data[2]) == 0xBF) {
        data += 3;
        len -= 3;
    }
    XmlParser xp{data, data + len};
    if (!xp.skip_misc()) return nullptr;
    return xp.parse_element(0);
}

// --- DASH helpers ----------------------------------------------------------

bool ParseByteRange(const std::string& range, uint64_t* off, uint64_t* len) {
    const size_t dash = range.find('-');
    if (dash == std::string::npos || dash == 0 || dash + 1 >= range.size())
        return false;
    const std::string sa = range.substr(0, dash);
    const std::string sb = range.substr(dash + 1);
    char* e1 = nullptr;
    char* e2 = nullptr;
    const unsigned long long a = std::strtoull(sa.c_str(), &e1, 10);
    const unsigned long long b = std::strtoull(sb.c_str(), &e2, 10);
    if (!e1 || *e1 != '\0' || !e2 || *e2 != '\0' || b < a) return false;
    *off = static_cast<uint64_t>(a);
    *len = static_cast<uint64_t>(b - a + 1);
    return true;
}

std::string ApplyBaseUrl(const XmlNode* node, const std::string& parent_base) {
    if (!node) return parent_base;
    const XmlNode* bu = node->FirstChild("BaseURL");
    if (!bu) return parent_base;
    const std::string text = Trim(bu->text);
    if (text.empty()) return parent_base;
    return ResolveUrl(parent_base, text);
}

bool HasDrmProtection(const XmlNode* node) {
    if (!node) return false;
    for (const XmlNode* cp : node->Children("ContentProtection")) {
        const std::string val = ToLower(cp->Attr("value"));
        if (val == "none" || val == "clear") continue;
        return true;
    }
    return false;
}

std::string FormatUintWithSpec(uint64_t v, const std::string& fmt) {
    // Support DASH format specifiers like "%05d" or "%d".
    if (fmt.empty()) return std::to_string(v);
    int width = 0;
    bool zero_pad = false;
    size_t i = 0;
    if (i < fmt.size() && fmt[i] == '%') ++i;
    if (i < fmt.size() && fmt[i] == '0') { zero_pad = true; ++i; }
    while (i < fmt.size() && std::isdigit(static_cast<unsigned char>(fmt[i]))) {
        width = width * 10 + (fmt[i] - '0');
        ++i;
    }
    if (width > 32) width = 32;
    std::string s = std::to_string(v);
    if (width > 0 && static_cast<int>(s.size()) < width) {
        s.insert(0, static_cast<size_t>(width - static_cast<int>(s.size())),
                 zero_pad ? '0' : ' ');
    }
    return s;
}

// Expand DASH SegmentTemplate tokens: $RepresentationID$, $Bandwidth$,
// $Number$, $Time$ (with optional %0Nd width specifier) and $$.
std::string ExpandTemplate(const std::string& tmpl,
                           const std::string& rep_id,
                           uint64_t bandwidth,
                           uint64_t number,
                           uint64_t time_val,
                           bool* had_unknown_token = nullptr) {
    std::string out;
    out.reserve(tmpl.size() + 32);
    for (size_t i = 0; i < tmpl.size(); ++i) {
        if (tmpl[i] != '$') { out.push_back(tmpl[i]); continue; }
        const size_t end = tmpl.find('$', i + 1);
        if (end == std::string::npos) { out.push_back('$'); continue; }
        const std::string tok = tmpl.substr(i + 1, end - i - 1);
        i = end;
        if (tok.empty()) {
            out.push_back('$');
            continue;
        }
        const size_t pct = tok.find('%');
        const std::string name = pct == std::string::npos ? tok : tok.substr(0, pct);
        const std::string fmt  = pct == std::string::npos ? std::string() : tok.substr(pct);
        if (name == "RepresentationID") {
            out += rep_id;
        } else if (name == "Bandwidth") {
            out += FormatUintWithSpec(bandwidth, fmt);
        } else if (name == "Number") {
            out += FormatUintWithSpec(number, fmt);
        } else if (name == "Time") {
            out += FormatUintWithSpec(time_val, fmt);
        } else {
            if (had_unknown_token) *had_unknown_token = true;
            out += "$" + tok + "$";
        }
    }
    return out;
}

struct MergedTemplate {
    bool           present = false;
    std::string    initialization;
    std::string    media;
    uint64_t       timescale = 1;
    uint64_t       duration = 0;
    uint64_t       start_number = 1;
    const XmlNode* timeline = nullptr;
};

void ApplyTemplateNode(const XmlNode* node, MergedTemplate& dst) {
    if (!node) return;
    dst.present = true;
    const std::string init = node->Attr("initialization");
    if (!init.empty()) dst.initialization = init;
    const std::string media = node->Attr("media");
    if (!media.empty()) dst.media = media;
    const std::string ts = node->Attr("timescale");
    if (!ts.empty()) {
        const uint64_t v = std::strtoull(ts.c_str(), nullptr, 10);
        if (v > 0) dst.timescale = v;
    }
    const std::string dur = node->Attr("duration");
    if (!dur.empty()) dst.duration = std::strtoull(dur.c_str(), nullptr, 10);
    const std::string sn = node->Attr("startNumber");
    if (!sn.empty()) dst.start_number = std::strtoull(sn.c_str(), nullptr, 10);
    if (const XmlNode* tl = node->FirstChild("SegmentTimeline"))
        dst.timeline = tl;
}

bool BuildTrackFromTemplate(const MergedTemplate& tpl,
                            const std::string& base_url,
                            double period_dur_sec,
                            Track& track,
                            bool* out_unsupported) {
    if (tpl.media.empty()) return false;

    if (!tpl.initialization.empty()) {
        bool unk = false;
        const std::string init_rel =
            ExpandTemplate(tpl.initialization, track.id, track.bandwidth, 0, 0, &unk);
        if (unk) { if (out_unsupported) *out_unsupported = true; return false; }
        track.init_url = ResolveUrl(base_url, init_rel);
    }

    if (tpl.timeline) {
        uint64_t cur_t = 0;
        uint64_t cur_num = tpl.start_number;
        const uint64_t end_t = (period_dur_sec > 0.0)
            ? static_cast<uint64_t>(std::llround(period_dur_sec * static_cast<double>(tpl.timescale)))
            : 0;
        const auto s_nodes = tpl.timeline->Children("S");
        for (size_t idx = 0; idx < s_nodes.size(); ++idx) {
            const XmlNode* s = s_nodes[idx];
            const std::string t_str = s->Attr("t");
            const std::string d_str = s->Attr("d");
            const std::string r_str = s->Attr("r");
            if (!t_str.empty()) cur_t = std::strtoull(t_str.c_str(), nullptr, 10);
            const uint64_t d = std::strtoull(d_str.c_str(), nullptr, 10);
            if (d == 0) return false;

            long long r = 0;
            if (!r_str.empty()) r = std::strtoll(r_str.c_str(), nullptr, 10);

            uint64_t reps = 1;
            if (r >= 0) {
                reps = static_cast<uint64_t>(r) + 1;
            } else {
                // r="-1": repeat until the next <S t="..."> or end of period.
                uint64_t limit_t = end_t;
                if (idx + 1 < s_nodes.size()) {
                    const std::string nt = s_nodes[idx + 1]->Attr("t");
                    if (!nt.empty()) limit_t = std::strtoull(nt.c_str(), nullptr, 10);
                }
                if (limit_t <= cur_t) return false;
                reps = (limit_t - cur_t + d - 1) / d;
            }
            if (track.segments.size() + reps > kMaxSegments) {
                if (out_unsupported) *out_unsupported = true;
                return false;
            }
            for (uint64_t k = 0; k < reps; ++k) {
                bool unk = false;
                const std::string rel =
                    ExpandTemplate(tpl.media, track.id, track.bandwidth, cur_num, cur_t, &unk);
                if (unk) { if (out_unsupported) *out_unsupported = true; return false; }
                Segment seg;
                seg.url = ResolveUrl(base_url, rel);
                track.segments.push_back(std::move(seg));
                cur_t += d;
                ++cur_num;
            }
        }
        return !track.segments.empty();
    }

    // Fixed-duration SegmentTemplate (no SegmentTimeline): needs period duration.
    if (tpl.duration == 0 || period_dur_sec <= 0.0) {
        if (out_unsupported) *out_unsupported = true;
        return false;
    }
    const double seg_sec =
        static_cast<double>(tpl.duration) / static_cast<double>(tpl.timescale);
    if (seg_sec <= 0.0) return false;
    const uint64_t count =
        static_cast<uint64_t>(std::ceil(period_dur_sec / seg_sec - 1e-6));
    if (count == 0 || count > kMaxSegments) {
        if (out_unsupported) *out_unsupported = true;
        return false;
    }
    track.segments.reserve(static_cast<size_t>(count));
    for (uint64_t k = 0; k < count; ++k) {
        const uint64_t num = tpl.start_number + k;
        const uint64_t t   = k * tpl.duration;
        bool unk = false;
        const std::string rel =
            ExpandTemplate(tpl.media, track.id, track.bandwidth, num, t, &unk);
        if (unk) { if (out_unsupported) *out_unsupported = true; return false; }
        Segment seg;
        seg.url = ResolveUrl(base_url, rel);
        track.segments.push_back(std::move(seg));
    }
    return !track.segments.empty();
}

bool BuildTrackFromSegmentList(const XmlNode* list_node,
                               const std::string& base_url,
                               Track& track) {
    if (!list_node) return false;
    if (const XmlNode* init = list_node->FirstChild("Initialization")) {
        const std::string su = init->Attr("sourceURL");
        track.init_url = su.empty() ? base_url : ResolveUrl(base_url, su);
        const std::string rng = init->Attr("range");
        if (!rng.empty()) {
            track.init_ranged = ParseByteRange(rng, &track.init_offset, &track.init_length);
        }
    }
    const auto urls = list_node->Children("SegmentURL");
    if (urls.empty() || urls.size() > kMaxSegments) return false;
    track.segments.reserve(urls.size());
    for (const XmlNode* u : urls) {
        Segment seg;
        const std::string m = u->Attr("media");
        seg.url = m.empty() ? base_url : ResolveUrl(base_url, m);
        const std::string rng = u->Attr("mediaRange");
        if (!rng.empty()) {
            if (!ParseByteRange(rng, &seg.byte_offset, &seg.byte_length))
                return false;
            seg.ranged = true;
        }
        track.segments.push_back(std::move(seg));
    }
    return !track.segments.empty();
}

enum class MediaKind { Unknown, Video, Audio, Ignore };

MediaKind ClassifyAdaptationSet(const XmlNode* as, const XmlNode* rep) {
    const std::string ct = ToLower(as->Attr("contentType"));
    const std::string mime = ToLower(
        !rep->Attr("mimeType").empty() ? rep->Attr("mimeType") : as->Attr("mimeType"));
    if (ct == "text" || ct == "image" ||
        mime.rfind("text/", 0) == 0 || mime.rfind("image/", 0) == 0 ||
        mime.rfind("application/", 0) == 0) {
        return MediaKind::Ignore;
    }
    if (ct == "video" || mime.rfind("video/", 0) == 0) return MediaKind::Video;
    if (ct == "audio" || mime.rfind("audio/", 0) == 0) return MediaKind::Audio;
    if (!rep->Attr("width").empty() || !rep->Attr("height").empty() ||
        !as->Attr("width").empty() || !as->Attr("height").empty()) {
        return MediaKind::Video;
    }
    if (!rep->Attr("audioSamplingRate").empty() || !as->Attr("audioSamplingRate").empty())
        return MediaKind::Audio;
    return MediaKind::Unknown;
}

bool TrackBetter(const Track& cand, const Track& cur, bool is_video) {
    // Prefer MP4/fMP4 containers over WebM when codecs are compatible with
    // Muxer's .mp4 output, then highest resolution (for video) and bandwidth.
    const bool cand_mp4 = ToLower(cand.mime).find("mp4") != std::string::npos;
    const bool cur_mp4  = ToLower(cur.mime).find("mp4") != std::string::npos;
    if (is_video && cand.height != cur.height) return cand.height > cur.height;
    if (cand_mp4 != cur_mp4) return cand_mp4;
    return cand.bandwidth > cur.bandwidth;
}

size_t ManifestWrite(char* ptr, size_t size, size_t nmemb, void* ud) {
    auto* out = static_cast<std::string*>(ud);
    const size_t n = size * nmemb;
    if (out->size() + n > kMaxManifestBytes) return 0;
    out->append(ptr, n);
    return n;
}

int ManifestCancelCb(void* ud, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto* cancel = static_cast<std::atomic<bool>*>(ud);
    return (cancel && cancel->load()) ? 1 : 0;
}

}  // namespace

double ParseIsoDuration(const std::string& iso) {
    // ISO 8601 duration: P[nY][nM][nD][T[nH][nM][nS]]
    const std::string s = Trim(iso);
    if (s.size() < 2 || (s[0] != 'P' && s[0] != 'p')) return -1.0;
    double total = 0.0;
    bool in_time = false;
    bool any = false;
    size_t i = 1;
    while (i < s.size()) {
        if (s[i] == 'T' || s[i] == 't') { in_time = true; ++i; continue; }
        char* endp = nullptr;
        const double val = std::strtod(s.c_str() + i, &endp);
        if (!endp || endp == s.c_str() + i || endp >= s.c_str() + s.size())
            return -1.0;
        const char unit = static_cast<char>(
            std::toupper(static_cast<unsigned char>(*endp)));
        i = static_cast<size_t>(endp - s.c_str()) + 1;
        any = true;
        if (!in_time) {
            if (unit == 'D') total += val * 86400.0;
            else if (unit == 'Y') total += val * 365.0 * 86400.0;
            else if (unit == 'M') total += val * 30.0 * 86400.0;
            else return -1.0;
        } else {
            if (unit == 'H') total += val * 3600.0;
            else if (unit == 'M') total += val * 60.0;
            else if (unit == 'S') total += val;
            else return -1.0;
        }
    }
    return any ? total : -1.0;
}

ParseResult Parse(const std::string& xml, const std::string& manifest_url) {
    ParseResult out;
    auto root = ParseXml(xml);
    if (!root || root->tag != "MPD") {
        out.error = "Invalid DASH manifest (missing <MPD> root).";
        return out;
    }

    if (ToLower(root->Attr("type")) == "dynamic") {
        out.is_live = true;
        out.error = "Live DASH streams are not supported yet.";
        return out;
    }

    const double mpd_dur = ParseIsoDuration(root->Attr("mediaPresentationDuration"));
    const std::string mpd_base = ApplyBaseUrl(root.get(), manifest_url);

    // Collect periods that actually carry AdaptationSets (skip empty ad markers).
    std::vector<const XmlNode*> media_periods;
    for (const XmlNode* p : root->Children("Period")) {
        if (!p->Attr("href").empty()) {
            // Remote XLink period: hand off to fallback.
            out.unsupported = true;
            out.error = "Remote XLink DASH periods are not supported natively.";
            return out;
        }
        if (!p->Children("AdaptationSet").empty()) media_periods.push_back(p);
    }
    if (media_periods.empty()) {
        out.error = "DASH manifest contains no media periods.";
        return out;
    }
    if (media_periods.size() > 1) {
        out.unsupported = true;
        out.error = "Multi-period DASH manifests require yt-dlp fallback.";
        return out;
    }

    const XmlNode* period = media_periods[0];
    double period_dur = ParseIsoDuration(period->Attr("duration"));
    if (period_dur <= 0.0) period_dur = mpd_dur;
    const std::string period_base = ApplyBaseUrl(period, mpd_base);

    MergedTemplate period_tpl;
    ApplyTemplateNode(period->FirstChild("SegmentTemplate"), period_tpl);

    bool saw_drm = false;
    bool saw_unsupported = false;

    for (const XmlNode* as : period->Children("AdaptationSet")) {
        const bool as_drm = HasDrmProtection(as);
        const std::string as_base = ApplyBaseUrl(as, period_base);

        MergedTemplate as_tpl = period_tpl;
        ApplyTemplateNode(as->FirstChild("SegmentTemplate"), as_tpl);
        const XmlNode* as_list = as->FirstChild("SegmentList");

        for (const XmlNode* rep : as->Children("Representation")) {
            const MediaKind kind = ClassifyAdaptationSet(as, rep);
            if (kind != MediaKind::Video && kind != MediaKind::Audio) continue;

            if (as_drm || HasDrmProtection(rep)) {
                saw_drm = true;
                continue;
            }

            Track tr;
            tr.id = rep->Attr("id");
            tr.mime = !rep->Attr("mimeType").empty() ? rep->Attr("mimeType") : as->Attr("mimeType");
            tr.codecs = !rep->Attr("codecs").empty() ? rep->Attr("codecs") : as->Attr("codecs");
            tr.bandwidth = std::strtoull(rep->Attr("bandwidth").c_str(), nullptr, 10);
            tr.width = std::atoi((!rep->Attr("width").empty() ? rep->Attr("width") : as->Attr("width")).c_str());
            tr.height = std::atoi((!rep->Attr("height").empty() ? rep->Attr("height") : as->Attr("height")).c_str());

            const std::string rep_base = ApplyBaseUrl(rep, as_base);
            MergedTemplate rep_tpl = as_tpl;
            ApplyTemplateNode(rep->FirstChild("SegmentTemplate"), rep_tpl);
            const XmlNode* rep_list = rep->FirstChild("SegmentList")
                ? rep->FirstChild("SegmentList") : as_list;

            bool built = false;
            if (rep_tpl.present) {
                built = BuildTrackFromTemplate(rep_tpl, rep_base, period_dur,
                                               tr, &saw_unsupported);
            } else if (rep_list) {
                built = BuildTrackFromSegmentList(rep_list, rep_base, tr);
            } else if (!rep_base.empty() && rep_base != manifest_url) {
                // On-Demand profile: single self-contained file at BaseURL
                // (with or without <SegmentBase>).
                tr.whole_file = true;
                tr.whole_url = rep_base;
                built = true;
            } else {
                saw_unsupported = true;
            }
            if (!built) continue;

            if (kind == MediaKind::Video) {
                if (!out.has_video || TrackBetter(tr, out.video, true)) {
                    out.video = std::move(tr);
                    out.has_video = true;
                }
            } else {
                if (!out.has_audio || TrackBetter(tr, out.audio, false)) {
                    out.audio = std::move(tr);
                    out.has_audio = true;
                }
            }
        }
    }

    if (!out.has_video && !out.has_audio) {
        if (saw_drm) {
            out.is_drm = true;
            out.error = "DRM-protected DASH streams cannot be downloaded.";
        } else if (saw_unsupported) {
            out.unsupported = true;
            out.error = "Unsupported DASH manifest layout.";
        } else {
            out.error = "No downloadable video or audio tracks found in DASH manifest.";
        }
        return out;
    }

    // Audio-only MPD: promote audio into primary track if no video exists.
    if (!out.has_video && out.has_audio) {
        out.video = std::move(out.audio);
        out.has_video = true;
        out.has_audio = false;
    }

    out.ok = true;
    return out;
}

bool FetchManifest(const std::string& url,
                   const RequestContext& ctx,
                   std::atomic<bool>* cancel,
                   std::string* out_xml,
                   std::string* out_final_url,
                   std::string* out_error) {
    CURL* curl = curl_easy_init();
    if (!curl) {
        if (out_error) *out_error = "Could not initialize HTTP client.";
        return false;
    }
    ApplyTlsPolicy(curl);

    std::string body;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_slist* hdrs = nullptr;
    for (const auto& h : ctx.extra_headers) {
        if (!h.empty()) hdrs = curl_slist_append(hdrs, h.c_str());
    }
    ApplyRequestContext(curl, ctx, url, hdrs);

    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, ManifestWrite);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    if (cancel) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, ManifestCancelCb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, cancel);
    }

    const CURLcode rc = curl_easy_perform(curl);
    char* eff = nullptr;
    curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &eff);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    std::string final_url = eff ? std::string(eff) : url;

    curl_easy_cleanup(curl);
    if (hdrs) curl_slist_free_all(hdrs);

    if (cancel && cancel->load()) {
        if (out_error) *out_error = "Download stopped.";
        return false;
    }
    if (rc != CURLE_OK || body.empty()) {
        if (out_error) {
            std::ostringstream os;
            os << "Failed to fetch DASH manifest (" << curl_easy_strerror(rc);
            if (http_code > 0) os << ", HTTP " << http_code;
            os << ").";
            *out_error = os.str();
        }
        return false;
    }

    if (out_xml) *out_xml = std::move(body);
    if (out_final_url) *out_final_url = std::move(final_url);
    return true;
}

}  // namespace mpd
}  // namespace odm
