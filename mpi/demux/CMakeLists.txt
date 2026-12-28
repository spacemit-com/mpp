# =============================================================================
# demux - Demux Implementation
# =============================================================================
# Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
# MIT license.
# =============================================================================

cmake_minimum_required(VERSION 3.10)

option(DEMUX_BUILD_RTSP   "Build RTSP client"    ON)
option(DEMUX_BUILD_MP4    "Build MP4 demuxer"    ON)
option(DEMUX_BUILD_FLV    "Build FLV demuxer"    ON)
option(DEMUX_BUILD_RTMP   "Build RTMP client"    ON)
option(DEMUX_BUILD_TS     "Build TS demuxer"     ON)
option(DEMUX_BUILD_HLS    "Build HLS client"     ON)
option(DEMUX_BUILD_MKV    "Build Matroska demuxer" ON)

add_library(mpp_demux OBJECT
    demux.c
    adapter/rtmp_session.c
    adapter/socket_utils.c
    adapter/url_parser.c
)
target_link_libraries(mpp_demux PRIVATE ms_media)

foreach(format MP4 MKV FLV TS)
    if(DEMUX_BUILD_${format})
        string(TOLOWER "${format}" name)
        target_sources(mpp_demux PRIVATE adapter/${name}_demuxer.c)
        target_compile_definitions(mpp_demux PRIVATE DEMUX_${format}=1)
    endif()
endforeach()

if(DEMUX_BUILD_MP4 OR DEMUX_BUILD_MKV OR DEMUX_BUILD_FLV OR DEMUX_BUILD_TS OR DEMUX_BUILD_RTMP OR DEMUX_BUILD_RTSP)
    target_sources(mpp_demux PRIVATE adapter/video_sample.c)
endif()
if(DEMUX_BUILD_RTSP)
    target_sources(mpp_demux PRIVATE adapter/rtsp_client.c)
    target_compile_definitions(mpp_demux PRIVATE DEMUX_RTSP=1)
endif()
if(DEMUX_BUILD_RTMP)
    target_sources(mpp_demux PRIVATE adapter/rtmp_client.c)
    target_compile_definitions(mpp_demux PRIVATE DEMUX_RTMP=1)
endif()
if(DEMUX_BUILD_FLV OR (DEMUX_BUILD_HLS AND DEMUX_BUILD_TS))
    target_sources(mpp_demux PRIVATE adapter/http_client.c)
endif()
if(DEMUX_BUILD_HLS AND DEMUX_BUILD_TS)
    target_sources(mpp_demux PRIVATE adapter/hls_client.c)
    target_compile_definitions(mpp_demux PRIVATE DEMUX_HLS=1)
endif()

target_include_directories(mpp_demux
    PUBLIC
        ${MPP_INCLUDE_DIRS}
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
)

# Install
install(FILES
    "${CMAKE_SOURCE_DIR}/include/demux/demux_api.h"
    "${CMAKE_SOURCE_DIR}/include/demux/demux_type.h"
    DESTINATION "${MPP_INSTALL_INCLUDEDIR}/demux"
    OPTIONAL
)
