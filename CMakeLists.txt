cmake_minimum_required(VERSION 3.15.0)

project(ODM
        LANGUAGES C CXX
        VERSION 0.4.10)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Resolve the Ultralight SDK path relative to this file.
get_filename_component(UL_SDK_PATH "${CMAKE_CURRENT_SOURCE_DIR}/ultralight-sdk" REALPATH)

if(NOT EXISTS "${UL_SDK_PATH}/include/AppCore/App.h")
    message(FATAL_ERROR "Ultralight SDK not found at '${UL_SDK_PATH}'. "
                        "Please place the SDK under 'ultralight-sdk/'.")
endif()

# Reuse the SDK's own sample cmake macros (add_app, add_console_app, etc.)
list(PREPEND CMAKE_MODULE_PATH "${UL_SDK_PATH}/samples/cmake")
include(Common)

# --- libcurl (HTTP/multi-segment download engine) ---------------------------
# We support two ways to provide libcurl dev files:
#   1. vcpkg: pass -DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake
#   2. A pre-built curl tree: -DCURL_ROOT="C:/path/to/curl"
find_package(CURL REQUIRED COMPONENTS HTTP HTTPS)

# --- MediaInfoLib (media analysis for the Properties dialog) ----------------
# Provided by vcpkg: `vcpkg install libmediainfo:x64-windows`.
find_package(MediaInfoLib CONFIG REQUIRED)

# --- FFmpeg (libavformat/libavcodec: lossless mux of split HLS/CMAF tracks) -
# Provided by vcpkg: `vcpkg install ffmpeg[core,avcodec,avformat]:x64-windows`.
find_package(FFMPEG REQUIRED)

# ---------------------------------------------------------------------------
# Our app target. We use Ultralight's add_app() helper which handles linking
# Ultralight/AppCore/WebCore/UltralightCore as well as copying the runtime
# DLLs and resources into the install output.
# ---------------------------------------------------------------------------
set(APP_NAME ODM)

add_app(${APP_NAME}
    src/main.cpp
    src/ODMApp.h
    src/ODMApp.cpp
    src/Downloader.h
    src/Downloader.cpp
    src/HlsDownloader.h
    src/HlsDownloader.cpp
    src/DashDownloader.h
    src/DashDownloader.cpp
    src/MpdParser.h
    src/MpdParser.cpp
    src/YtDlp.h
    src/YtDlp.cpp
    src/YtDlpDownloader.h
    src/YtDlpDownloader.cpp
    src/Muxer.h
    src/Muxer.cpp
    src/BridgeServer.h
    src/BridgeServer.cpp
    src/UpdateCheck.h
    src/UpdateCheck.cpp
    src/TrackId.h
    src/TrackId.cpp
    src/Checksum.h
    src/Checksum.cpp
    src/VirusScan.h
    src/VirusScan.cpp
)

# Embed the application icon into the Windows executable's resource section.
# icons/odm.ico holds the real 16–256 frames. A lone 32px image is what
# Explorer and the taskbar enlarge, which is why the icon looked blocky.
if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/icons/odm.ico")
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/app.rc.in"
        "${CMAKE_CURRENT_BINARY_DIR}/app.rc"
        @ONLY)
    set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/app.rc"
        PROPERTIES OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/icons/odm.ico")
    target_sources(${APP_NAME} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/app.rc")
endif()

# Pull libcurl, MediaInfoLib and FFmpeg into the link line. FFmpeg's vcpkg
# port exports plain variables (no imported target), hence the trio below.
target_link_libraries(${APP_NAME} PRIVATE CURL::libcurl mediainfo)
target_include_directories(${APP_NAME} PRIVATE ${FFMPEG_INCLUDE_DIRS})
target_link_directories(${APP_NAME} PRIVATE ${FFMPEG_LIBRARY_DIRS})
target_link_libraries(${APP_NAME} PRIVATE ${FFMPEG_LIBRARIES})

# WinSock for the browser bridge server (localhost HTTP, no external deps).
if(WIN32)
    target_link_libraries(${APP_NAME} PRIVATE ws2_32 bcrypt)
endif()

# Make file:// URLs resolve to our assets/ folder next to the executable.
# ODM_VERSION comes from project(VERSION) above so the number the bridge
# reports (and the extension popup shows) cannot drift from the one the
# release is cut with.
target_compile_definitions(${APP_NAME} PRIVATE
    ULTRALIGHT_FILESYSTEM_PATH="./assets/"
    ODM_VERSION="${PROJECT_VERSION}")

# Copy our UI assets next to the binary for local testing / when running
# straight out of the build dir (the add_app macro already installs assets/
# into the install path, but we also want them adjacent to the .exe in build).
add_custom_command(TARGET ${APP_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/assets"
        "$<TARGET_FILE_DIR:${APP_NAME}>/assets"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${UL_SDK_PATH}/resources"
        "$<TARGET_FILE_DIR:${APP_NAME}>/assets/resources"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${UL_SDK_PATH}/bin"
        "$<TARGET_FILE_DIR:${APP_NAME}>")

# --- Tests ------------------------------------------------------------------
# Off by default: the app itself has no test dependencies and a plain build
# should not pay for one. Enable with -DODM_BUILD_TESTS=ON, then run
# `ctest -C Release` (or the executable directly) from the build dir.
option(ODM_BUILD_TESTS "Build the test executables" OFF)
if(ODM_BUILD_TESTS)
    enable_testing()

    # The UI and the extension are plain scripts with no build step, so their
    # tests run under Node. When Node is missing those tests are skipped rather
    # than failed: a C++-only toolchain should still get a green `ctest`.
    find_program(ODM_NODE_EXECUTABLE NAMES node nodejs)
    if(NOT ODM_NODE_EXECUTABLE)
        message(STATUS "node not found -- the JavaScript tests will be skipped")
    endif()
    function(odm_add_js_test name script)
        if(ODM_NODE_EXECUTABLE)
            add_test(NAME ${name}
                     COMMAND "${ODM_NODE_EXECUTABLE}"
                             "${CMAKE_CURRENT_SOURCE_DIR}/${script}")
        endif()
    endfunction()

    # Asserts that a permanently failing download stops re-launching itself
    # after a bounded number of attempts. Pure logic; no network access.
    odm_add_js_test(retry_policy tools/retry_policy_test.js)

    # Asserts the extension id the bridge trusts is the one Chrome derives
    # from the manifest key. Reads both files; no network access.
    odm_add_js_test(extension_identity tools/extension_identity_test.js)

    # Asserts a Vimeo stream is recognized by the sniffer and handed to the
    # app as a yt-dlp page resolve. Vimeo's manifest is a playlist.json on
    # vimeocdn — none of the shapes the sniffer knew — so the panel sat on
    # Asserts a Vimeo stream reaches the app as a yt-dlp page hand-off instead
    # of stalling on "Searching for stream..." forever. Runs under Node; no network access.
    odm_add_js_test(vimeo_handoff tools/vimeo_handoff_test.js)

    # Asserts MV3 cold-start download gating, session hydration, sniffer noise
    # filtering, non-locking MSE probe, idle tab polling, and popup site rules.
    odm_add_js_test(extension_behavior tools/extension_behavior_test.js)

    # Asserts every curl handle carries the revocation-soft-fail TLS policy:
    # Schannel's default hard-fail killed downloads (MediaFire's CDN) whose
    # revocation endpoint is unreachable, while the browser soft-fails and
    # gets through. Runs under Node; no network access.
    odm_add_js_test(tls_policy tools/tls_policy_test.js)

    # Asserts simultaneous downloads start in parallel up to maxConcurrent,
    # overflow queues in FIFO order, and per-job pause stops only that job.
    odm_add_js_test(simultaneous_jobs tools/simultaneous_jobs_test.js)

    # Asserts the yt-dlp route recognizes the Vimeo URL shapes and rewrites
    # them to the player form before yt-dlp sees them (the API form dies on a
    # revoked OAuth token). Pure URL logic; no network access.
    add_executable(ytdlp_url_test
        tools/ytdlp_url_test.cpp
        src/YtDlp.cpp)
    target_include_directories(ytdlp_url_test PRIVATE src)
    add_test(NAME ytdlp_url COMMAND ytdlp_url_test)
    # Asserts that hand-off cookies stay on the site they were captured on
    # when a download is redirected. Talks to two throwaway HTTP servers it
    # starts on loopback; no network access.
    add_executable(cookie_scope_test
        tools/cookie_scope_test.cpp
        src/Downloader.cpp)
    target_include_directories(cookie_scope_test PRIVATE src)
    target_link_libraries(cookie_scope_test PRIVATE CURL::libcurl)
    if(WIN32)
        target_link_libraries(cookie_scope_test PRIVATE ws2_32)
    endif()
    add_test(NAME cookie_scope COMMAND cookie_scope_test)

    # Asserts a file is split across connections only when the server honors
    # Range, and that a wrong file is never reported as finished. Serves
    # itself over loopback; no network access.
    add_executable(range_handling_test
        tools/range_handling_test.cpp
        src/Downloader.cpp)
    target_include_directories(range_handling_test PRIVATE src)
    target_link_libraries(range_handling_test PRIVATE CURL::libcurl)
    if(WIN32)
        target_link_libraries(range_handling_test PRIVATE ws2_32)
    endif()
    add_test(NAME range_handling COMMAND range_handling_test)

    # Asserts a resume sidecar is only trusted while the partial file it
    # describes is still on disk, so a deleted or replaced download can never
    # come back as a zero-holed "completed" file. Serves itself over loopback.
    add_executable(resume_integrity_test
        tools/resume_integrity_test.cpp
        src/Downloader.cpp
        src/YtDlpDownloader.cpp
        src/YtDlp.cpp
        src/Muxer.cpp)
    target_include_directories(resume_integrity_test PRIVATE src ${FFMPEG_INCLUDE_DIRS})
    target_link_directories(resume_integrity_test PRIVATE ${FFMPEG_LIBRARY_DIRS})
    target_link_libraries(resume_integrity_test PRIVATE CURL::libcurl ${FFMPEG_LIBRARIES})
    if(WIN32)
        target_link_libraries(resume_integrity_test PRIVATE ws2_32)
    endif()
    add_test(NAME resume_integrity COMMAND resume_integrity_test)

    # Asserts that cancelling a job is reported as Stopped and never as Failed
    # (the UI auto-retries a failure, so the difference is whether a cancelled
    # download restarts itself). Serves itself over loopback; no network access.
    add_executable(stop_status_test
        tools/stop_status_test.cpp
        src/DashDownloader.cpp
        src/HlsDownloader.cpp
        src/TrackId.cpp
        src/Downloader.cpp
        src/Muxer.cpp)
    target_include_directories(stop_status_test PRIVATE src ${FFMPEG_INCLUDE_DIRS})
    target_link_directories(stop_status_test PRIVATE ${FFMPEG_LIBRARY_DIRS})
    target_link_libraries(stop_status_test PRIVATE CURL::libcurl ${FFMPEG_LIBRARIES})
    if(WIN32)
        target_link_libraries(stop_status_test PRIVATE ws2_32)
    endif()
    add_test(NAME stop_status COMMAND stop_status_test)

    # Asserts a leftover pre-mux track is only reused when it belongs to the
    # stream being downloaded. Filesystem only; no network access.
    add_executable(track_id_test
        tools/track_id_test.cpp
        src/TrackId.cpp)
    target_include_directories(track_id_test PRIVATE src)
    add_test(NAME track_id COMMAND track_id_test)

    # Asserts that the bridge only answers to its own loopback name, so a page
    # that has rebound its domain to 127.0.0.1 cannot read the token. Binds
    # 127.0.0.1:47931; no network access.
    add_executable(bridge_host_test
        tools/bridge_host_test.cpp
        src/BridgeServer.cpp
        src/YtDlp.cpp)
    target_include_directories(bridge_host_test PRIVATE src)
    target_compile_definitions(bridge_host_test PRIVATE
        ODM_VERSION="${PROJECT_VERSION}")
    if(WIN32)
        target_link_libraries(bridge_host_test PRIVATE ws2_32)
    endif()
    add_test(NAME bridge_host COMMAND bridge_host_test)

    # Asserts an extra request header can never end its own header line, so a
    # hand-off cannot split one request into two. Binds 127.0.0.1:47932.
    add_executable(header_injection_test
        tools/header_injection_test.cpp
        src/BridgeServer.cpp
        src/YtDlp.cpp)
    target_include_directories(header_injection_test PRIVATE src)
    target_compile_definitions(header_injection_test PRIVATE
        ODM_VERSION="${PROJECT_VERSION}")
    if(WIN32)
        target_link_libraries(header_injection_test PRIVATE ws2_32)
    endif()
    add_test(NAME header_injection COMMAND header_injection_test)

    # Asserts the update check only speaks up for a genuinely newer release,
    # validates asset URLs/digests, and extracts/verifies update archives.
    add_executable(update_check_test
        tools/update_check_test.cpp
        src/UpdateCheck.cpp
        src/Checksum.cpp
        src/BridgeServer.cpp
        src/YtDlp.cpp)
    target_include_directories(update_check_test PRIVATE src)
    target_compile_definitions(update_check_test PRIVATE
        ODM_VERSION="${PROJECT_VERSION}")
    target_link_libraries(update_check_test PRIVATE CURL::libcurl)
    if(WIN32)
        target_link_libraries(update_check_test PRIVATE ws2_32 bcrypt)
    endif()
    add_test(NAME update_check COMMAND update_check_test)

    # Asserts MD5, SHA-1, SHA-256, and SHA-512 checksum parsing, computation,
    # and verification against matching and corrupted files. Filesystem only.
    add_executable(checksum_test
        tools/checksum_test.cpp
        src/Checksum.cpp)
    target_include_directories(checksum_test PRIVATE src)
    if(WIN32)
        target_link_libraries(checksum_test PRIVATE bcrypt)
    endif()
    add_test(NAME checksum COMMAND checksum_test)

    # Asserts Windows Defender CLI output parsing (clean, threat, multiple
    # threats, errors) and file-scanning edge cases (missing file, missing CLI).
    add_executable(virus_scan_test
        tools/virus_scan_test.cpp
        src/VirusScan.cpp)
    target_include_directories(virus_scan_test PRIVATE src)
    add_test(NAME virus_scan COMMAND virus_scan_test)

    # Asserts MPEG-DASH .mpd manifest parsing (SegmentTemplate, SegmentTimeline,
    # SegmentList, BaseURL, DRM/live gates) and end-to-end loopback download.
    add_executable(mpd_parser_test
        tools/mpd_parser_test.cpp
        src/MpdParser.cpp
        src/HlsDownloader.cpp
        src/Downloader.cpp
        src/Muxer.cpp
        src/TrackId.cpp)
    target_include_directories(mpd_parser_test PRIVATE src ${FFMPEG_INCLUDE_DIRS})
    target_link_directories(mpd_parser_test PRIVATE ${FFMPEG_LIBRARY_DIRS})
    target_link_libraries(mpd_parser_test PRIVATE CURL::libcurl ${FFMPEG_LIBRARIES})
    if(WIN32)
        target_link_libraries(mpd_parser_test PRIVATE ws2_32 bcrypt)
    endif()
    add_test(NAME mpd_parser COMMAND mpd_parser_test)
endif()

# yt-dlp.exe (YouTube extraction) is not in the repository -- it is a 17 MB
# binary that updates itself. tools/package.ps1 downloads it when building a
# release; for a local build, drop it in tools/ and it lands next to ODM.exe.
# Without it everything else still builds and runs, YouTube links aside.
if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tools/yt-dlp.exe")
    add_custom_command(TARGET ${APP_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/yt-dlp.exe"
            "$<TARGET_FILE_DIR:${APP_NAME}>/yt-dlp.exe")
endif()
