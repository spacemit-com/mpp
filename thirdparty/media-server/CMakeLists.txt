# MPP ships the board's RISC-V64 shared object and the headers used to compile
# its adapters. See README.md for provenance.
set(MEDIA_SERVER_ROOT "${CMAKE_CURRENT_LIST_DIR}")
set(MEDIA_SERVER_LIBRARY
    "${MEDIA_SERVER_ROOT}/lib/riscv64-linux-gnu/libmedia-server.so.1.0.0")
set(MEDIA_SERVER_INCLUDE_ROOT "${MEDIA_SERVER_ROOT}/include")

if(NOT EXISTS "${MEDIA_SERVER_INCLUDE_ROOT}/libmov/include/mov-reader.h")
    message(FATAL_ERROR "media-server headers are missing from ${MEDIA_SERVER_INCLUDE_ROOT}")
endif()

set(MEDIA_SERVER_INCLUDE_DIRS
    "${MEDIA_SERVER_INCLUDE_ROOT}/libmpeg/include"
    "${MEDIA_SERVER_INCLUDE_ROOT}/libmov/include"
    "${MEDIA_SERVER_INCLUDE_ROOT}/libmkv/include"
    "${MEDIA_SERVER_INCLUDE_ROOT}/libflv/include"
    "${MEDIA_SERVER_INCLUDE_ROOT}/librtmp/include"
    "${MEDIA_SERVER_INCLUDE_ROOT}/libhls/include"
    "${MEDIA_SERVER_INCLUDE_ROOT}/librtp/include"
    "${MEDIA_SERVER_INCLUDE_ROOT}/librtsp/include"
    "${MEDIA_SERVER_INCLUDE_ROOT}/librtp/payload"
    "${MEDIA_SERVER_INCLUDE_ROOT}/ireader/avcodec/avcodec/include"
    "${MEDIA_SERVER_INCLUDE_ROOT}/ireader/avcodec/avbsf/include"
    "${MEDIA_SERVER_INCLUDE_ROOT}/ireader/avcodec/h264/include"
    "${MEDIA_SERVER_INCLUDE_ROOT}/ireader/avcodec/h265/include"
    "${MEDIA_SERVER_INCLUDE_ROOT}/ireader/sdk/libhttp/include"
    "${MEDIA_SERVER_INCLUDE_ROOT}/ireader/sdk/include")

if(NOT EXISTS "${MEDIA_SERVER_INCLUDE_ROOT}/libmov/include/mov-reader.h")
    message(FATAL_ERROR
        "media-server headers were not found under ${MEDIA_SERVER_INCLUDE_ROOT}")
endif()

add_library(mpp_media_server SHARED IMPORTED GLOBAL)
set_target_properties(mpp_media_server PROPERTIES
    IMPORTED_LOCATION "${MEDIA_SERVER_LIBRARY}"
    IMPORTED_SONAME "libmedia-server.so.1"
    INTERFACE_INCLUDE_DIRECTORIES "${MEDIA_SERVER_INCLUDE_DIRS}")

# Keep the existing internal target names for MPP modules and tests. They all
# resolve to the one bundled shared library.
add_library(ms_media INTERFACE)
target_link_libraries(ms_media INTERFACE mpp_media_server)
foreach(lib mpeg mov mkv flv rtmp hls rtp rtsp)
    add_library(ms_${lib} INTERFACE)
    target_link_libraries(ms_${lib} INTERFACE mpp_media_server)
endforeach()

install(FILES
    "${MEDIA_SERVER_ROOT}/lib/riscv64-linux-gnu/libmedia-server.so.1"
    "${MEDIA_SERVER_LIBRARY}"
    DESTINATION lib/spacemit-mpp COMPONENT Runtime)
install(FILES
    "${MEDIA_SERVER_ROOT}/LICENSE.media-server"
    "${MEDIA_SERVER_ROOT}/LICENSE.ireader-sdk"
    "${MEDIA_SERVER_ROOT}/LICENSE.ireader-avcodec"
    DESTINATION "${CMAKE_INSTALL_DOCDIR}" COMPONENT Documentation)
