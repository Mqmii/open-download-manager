#include "TrackId.h"

#include <fstream>

namespace odm {

namespace fs = std::filesystem;

fs::path TrackIdPath(const fs::path& track_file) {
    return fs::u8path(track_file.u8string() + ".id");
}

void WriteTrackId(const fs::path& track_file, uint64_t playlist_hash) {
    std::ofstream out(TrackIdPath(track_file), std::ios::binary | std::ios::trunc);
    if (!out) return;
    out.write(reinterpret_cast<const char*>(&playlist_hash),
              sizeof(playlist_hash));
}

bool TrackDone(const fs::path& track_file, uint64_t playlist_hash) {
    std::error_code ec;
    if (!fs::exists(track_file, ec) || ec || fs::file_size(track_file, ec) == 0 || ec)
        return false;
    // A workspace beside the file means the track was still being built.
    const std::string base = track_file.u8string();
    if (fs::exists(fs::u8path(base + ".hlsmeta"), ec)) return false;
    if (fs::exists(fs::u8path(base + ".hlsparts"), ec)) return false;
    if (fs::exists(fs::u8path(base + ".odmprog"), ec)) return false;

    std::ifstream in(TrackIdPath(track_file), std::ios::binary);
    if (!in) return false;
    uint64_t got = 0;
    in.read(reinterpret_cast<char*>(&got), sizeof(got));
    return in.gcount() == static_cast<std::streamsize>(sizeof(got)) &&
           got == playlist_hash;
}

}  // namespace odm
