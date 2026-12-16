# See README.md for the upstream revision and local changes.
add_library(ms_media INTERFACE)
foreach(lib mpeg mov mkv flv rtmp hls rtp rtsp)
    file(GLOB sources CONFIGURE_DEPENDS upstream/lib${lib}/source/*.c upstream/lib${lib}/src/*.c
        upstream/lib${lib}/payload/*.c)
    add_library(ms_${lib} STATIC ${sources})
    target_include_directories(ms_${lib} PUBLIC upstream/lib${lib}/include)
    target_compile_definitions(ms_${lib} PRIVATE NDEBUG)
    set_target_properties(ms_${lib} PROPERTIES POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden)
    target_link_libraries(ms_media INTERFACE ms_${lib})
endforeach()

target_link_libraries(ms_rtmp PRIVATE ms_flv)
target_include_directories(ms_rtp PUBLIC upstream/librtp/payload)
target_compile_definitions(ms_mpeg PRIVATE MPEG_H26X_VERIFY MPEG_ZERO_PAYLOAD_LENGTH
    MPEG_DAHUA_AAC_FROM_G711 MPEG_KEDA_H265_FROM_H264)
install(FILES upstream/LICENSE DESTINATION "${CMAKE_INSTALL_DOCDIR}"
        RENAME LICENSE.media-server COMPONENT Documentation)

file(GLOB rtsp_sources CONFIGURE_DEPENDS upstream/librtsp/source/client/*.c
    upstream/librtsp/source/server/*.c upstream/librtsp/source/sdp/*.c upstream/librtsp/source/utils/*.c)
file(GLOB_RECURSE rtsp_support CONFIGURE_DEPENDS upstream/ireader/*.c)
target_sources(ms_rtsp PRIVATE ${rtsp_sources} ${rtsp_support})
target_include_directories(ms_rtsp PUBLIC upstream/ireader/avcodec/avcodec/include
    upstream/ireader/avcodec/avbsf/include
        upstream/ireader/avcodec/h264/include upstream/ireader/avcodec/h265/include upstream/ireader/sdk/libhttp/include upstream/ireader/sdk/include)
target_include_directories(ms_rtp PRIVATE upstream/ireader/sdk/include)
target_link_libraries(ms_rtsp PRIVATE ms_rtp ms_mpeg ms_flv ms_mov ms_mkv)
target_compile_definitions(ms_rtsp PRIVATE __ERROR__=0)
target_link_libraries(ms_rtp PRIVATE m)

foreach(dep sdk avcodec)
    install(FILES upstream/ireader/${dep}/LICENSE DESTINATION "${CMAKE_INSTALL_DOCDIR}"
            RENAME LICENSE.ireader-${dep} COMPONENT Documentation)
endforeach()
