# Test executables (SYS + VB + integration + multi-process)
# Link libspacemit_mpp, including the shared logging implementation.

set(MPP_TEST_COMMON_DEFS _GNU_SOURCE)

function(mpp_add_test_executable name)
    add_executable(${name} ${name}.c)
    target_compile_definitions(${name} PRIVATE ${MPP_TEST_COMMON_DEFS})
    target_link_libraries(${name} PRIVATE mpp)
    target_include_directories(${name} PRIVATE ${MPP_INCLUDE_DIRS})
    add_test(NAME ${name} COMMAND $<TARGET_FILE:${name}>)
endfunction()

mpp_add_test_executable(test_sys)
mpp_add_test_executable(test_vb)
mpp_add_test_executable(test_integration)
mpp_add_test_executable(test_multiproc)

# RTSP pipeline test (demux + mux, needs ffmpeg)
add_executable(test_rtsp_pipeline test_rtsp_pipeline.c)
target_compile_definitions(test_rtsp_pipeline PRIVATE ${MPP_TEST_COMMON_DEFS})
target_include_directories(test_rtsp_pipeline PRIVATE ${MPP_INCLUDE_DIRS})
target_link_libraries(test_rtsp_pipeline PRIVATE mpp)

# RTSP pull test (demux only, needs ffmpeg/network source)
add_executable(test_rtsp_pull test_rtsp_pull.c)
target_compile_definitions(test_rtsp_pull PRIVATE ${MPP_TEST_COMMON_DEFS})
target_include_directories(test_rtsp_pull PRIVATE ${MPP_INCLUDE_DIRS})
target_link_libraries(test_rtsp_pull PRIVATE mpp)

# RTSP pull + VDEC decode test
add_executable(test_rtsp_vdec test_rtsp_vdec.c)
target_compile_definitions(test_rtsp_vdec PRIVATE ${MPP_TEST_COMMON_DEFS})
target_include_directories(test_rtsp_vdec PRIVATE ${MPP_INCLUDE_DIRS})
target_link_libraries(test_rtsp_vdec PRIVATE mpp)

# DEMUX file test (MP4/TS demuxing + bind to VDEC, save NV12 frames)
add_executable(test_demux_file test_demux_file.c)
target_compile_definitions(test_demux_file PRIVATE ${MPP_TEST_COMMON_DEFS})
target_include_directories(test_demux_file PRIVATE ${MPP_INCLUDE_DIRS})
target_link_libraries(test_demux_file PRIVATE mpp)

find_package(Python3 COMPONENTS Interpreter QUIET)

# TS demuxer raw dump test - dumps H.264 ES output for offline verification
if(DEMUX_BUILD_TS)
    add_executable(test_ts_dump test_ts_dump.c)
    target_compile_definitions(test_ts_dump PRIVATE ${MPP_TEST_COMMON_DEFS})
    target_include_directories(test_ts_dump PRIVATE ${MPP_INCLUDE_DIRS}
        ${CMAKE_SOURCE_DIR}/mpi/demux)
    target_link_libraries(test_ts_dump PRIVATE mpp)
endif()

if(DEMUX_BUILD_TS)
    add_executable(test_ts_roundtrip test_ts_roundtrip.c)
    target_include_directories(test_ts_roundtrip PRIVATE ${CMAKE_SOURCE_DIR}/mpi/demux ${CMAKE_SOURCE_DIR}/mpi/mux)
    target_link_libraries(test_ts_roundtrip PRIVATE mpp)
    if(Python3_Interpreter_FOUND AND NOT CMAKE_CROSSCOMPILING)
        add_test(NAME test_ts_roundtrip
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_ts_roundtrip.py $<TARGET_FILE:test_ts_roundtrip>)
        set_tests_properties(test_ts_roundtrip PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
        set(MPP_TS_UPSTREAM_SAMPLE "" CACHE FILEPATH "Path to media-server/libmpeg/test/fileSequence0.ts")
        if(MPP_TS_UPSTREAM_SAMPLE)
            add_test(NAME test_ts_upstream
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_ts_roundtrip.py
                    $<TARGET_FILE:test_ts_roundtrip> ${MPP_TS_UPSTREAM_SAMPLE})
            set_tests_properties(test_ts_upstream PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
        endif()
    endif()
endif()

# Optional Matroska packet and seek regression test.
if(DEMUX_BUILD_MKV AND DEMUX_BUILD_MP4)
    add_executable(test_demux_mkv test_demux_mkv.c)
    target_include_directories(test_demux_mkv PRIVATE ${MPP_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/mpi/demux)
    target_link_libraries(test_demux_mkv PRIVATE mpp)
    if(Python3_Interpreter_FOUND AND NOT CMAKE_CROSSCOMPILING)
        add_test(NAME test_demux_mkv
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_demux_mkv.py $<TARGET_FILE:test_demux_mkv>)
        set_tests_properties(test_demux_mkv PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    endif()
endif()

if(DEMUX_BUILD_RTMP AND DEMUX_BUILD_HLS AND DEMUX_BUILD_TS AND DEMUX_BUILD_FLV AND DEMUX_BUILD_MP4
   AND Python3_Interpreter_FOUND AND NOT CMAKE_CROSSCOMPILING)
    add_executable(test_media_network test_media_network.c)
    target_include_directories(test_media_network PRIVATE ${CMAKE_SOURCE_DIR}/mpi/demux ${CMAKE_SOURCE_DIR}/mpi/mux)
    target_link_libraries(test_media_network PRIVATE mpp ms_rtmp ms_flv)
    add_test(NAME test_media_network COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_media_network.py
        $<TARGET_FILE:test_media_network> $<$<BOOL:${DEMUX_BUILD_RTSP}>:--rtsp>)
    set_tests_properties(test_media_network PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
endif()

# DEMUX seek regression test (low-level demux API)
add_executable(test_demux_seek test_demux_seek.c)
target_compile_definitions(test_demux_seek PRIVATE ${MPP_TEST_COMMON_DEFS})
target_include_directories(test_demux_seek PRIVATE ${MPP_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/mpi/demux)
target_link_libraries(test_demux_seek PRIVATE mpp)

# Hardware-independent MP4 sample-reader allocation regression.
if(DEMUX_BUILD_MP4)
    add_executable(test_mp4_read_buffer test_mp4_read_buffer.c)
    target_compile_definitions(test_mp4_read_buffer PRIVATE ${MPP_TEST_COMMON_DEFS})
    target_include_directories(test_mp4_read_buffer PRIVATE ${MPP_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/mpi/demux)
    target_link_libraries(test_mp4_read_buffer PRIVATE mpp ms_mov ms_flv ms_rtsp)
    add_test(NAME test_mp4_read_buffer COMMAND $<TARGET_FILE:test_mp4_read_buffer>)
endif()

if(DEMUX_BUILD_MP4 AND DEMUX_BUILD_FLV AND DEMUX_BUILD_MKV AND Python3_Interpreter_FOUND AND NOT CMAKE_CROSSCOMPILING)
    add_executable(test_media_files test_media_files.c)
    target_include_directories(test_media_files PRIVATE ${CMAKE_SOURCE_DIR}/mpi/demux ${CMAKE_SOURCE_DIR}/mpi/mux)
    target_link_libraries(test_media_files PRIVATE mpp)
    add_test(NAME test_media_files COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_media_files.py
        $<TARGET_FILE:test_media_files>)
    set_tests_properties(test_media_files PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
endif()

# MUX shared Annex-B helpers regression test.
add_executable(test_mux_common test_mux_common.c)
target_compile_definitions(test_mux_common PRIVATE ${MPP_TEST_COMMON_DEFS})
target_include_directories(test_mux_common PRIVATE ${MPP_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/mpi/mux)
target_link_libraries(test_mux_common PRIVATE mpp ms_flv)
add_test(NAME test_mux_common COMMAND $<TARGET_FILE:test_mux_common>)

add_executable(test_mux_socket_disconnect
    test_mux_socket_disconnect.c
    ${CMAKE_SOURCE_DIR}/mpi/mux/mux_socket.c)
target_compile_definitions(test_mux_socket_disconnect PRIVATE ${MPP_TEST_COMMON_DEFS})
target_include_directories(test_mux_socket_disconnect PRIVATE
    ${MPP_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/mpi/mux)
add_test(NAME test_mux_socket_disconnect COMMAND $<TARGET_FILE:test_mux_socket_disconnect>)

add_executable(test_uvc test_uvc.c)
target_compile_definitions(test_uvc PRIVATE ${MPP_TEST_COMMON_DEFS})
target_link_libraries(test_uvc PRIVATE mpp)
target_include_directories(test_uvc PRIVATE ${MPP_INCLUDE_DIRS})
add_test(NAME test_uvc COMMAND $<TARGET_FILE:test_uvc>)

# UVC → VDEC → VENC integration test (MJPEG in, H.264 ES to file)
add_executable(test_uvc_vdec test_uvc_vdec.c)
target_compile_definitions(test_uvc_vdec PRIVATE ${MPP_TEST_COMMON_DEFS})
target_link_libraries(test_uvc_vdec PRIVATE mpp)
target_include_directories(test_uvc_vdec PRIVATE ${MPP_INCLUDE_DIRS})
add_test(NAME test_uvc_vdec COMMAND $<TARGET_FILE:test_uvc_vdec>)

# File-based single-module codec tests
add_executable(test_vi_venc_file test_vi_venc_file.c)
target_compile_definitions(test_vi_venc_file PRIVATE ${MPP_TEST_COMMON_DEFS})
target_link_libraries(test_vi_venc_file PRIVATE mpp)
target_include_directories(test_vi_venc_file PRIVATE ${MPP_INCLUDE_DIRS})

# VENC: API / format / param / multi-channel regression (select via --test).
# Uses synthetic NV12 frames, no external input required.
add_executable(test_venc venc/test_venc.c)
target_compile_definitions(test_venc PRIVATE ${MPP_TEST_COMMON_DEFS})
target_link_libraries(test_venc PRIVATE mpp)
target_include_directories(test_venc PRIVATE ${MPP_INCLUDE_DIRS})
add_test(NAME test_venc COMMAND $<TARGET_FILE:test_venc> --test api)

# Hardware-independent regressions against the actual plugin implementation.
# Unused hardware entry points are discarded; the layout test scripts ioctl.
foreach(name test_venc_rgb_mapping test_venc_rgb_layout test_venc_userptr)
    add_executable(${name} venc/${name}.c)
    target_compile_definitions(${name} PRIVATE ${MPP_TEST_COMMON_DEFS})
    target_include_directories(${name} PRIVATE ${MPP_INCLUDE_DIRS}
        ${CMAKE_SOURCE_DIR}/al/vcodec/linlonv5v7/include)
    target_link_options(${name} PRIVATE -Wl,--gc-sections)
    add_test(NAME ${name} COMMAND $<TARGET_FILE:${name}>)
endforeach()

# Synchronous borrowing and asynchronous input ownership with a fake AL.
add_executable(test_venc_input_sync venc/test_venc_input_sync.c)
target_compile_definitions(test_venc_input_sync PRIVATE ${MPP_TEST_COMMON_DEFS})
target_include_directories(test_venc_input_sync PRIVATE ${MPP_INCLUDE_DIRS})
target_link_libraries(test_venc_input_sync PRIVATE mpp)
target_link_options(test_venc_input_sync PRIVATE -Wl,--gc-sections)
add_test(NAME test_venc_input_sync COMMAND $<TARGET_FILE:test_venc_input_sync>)
set_tests_properties(test_venc_input_sync PROPERTIES TIMEOUT 10)

# Hardware-only USERPTR input regression; invoke explicitly on the codec device.
add_executable(test_venc_userptr_hw venc/test_venc_userptr_hw.c)
target_compile_definitions(test_venc_userptr_hw PRIVATE ${MPP_TEST_COMMON_DEFS})
target_include_directories(test_venc_userptr_hw PRIVATE ${MPP_INCLUDE_DIRS})
target_link_libraries(test_venc_userptr_hw PRIVATE mpp)

# VDEC: API / multi-codec / scale regression (select suites via --test)
# Paths are relative to this directory (test/), not project root.
set(TEST_VDEC_PARSE_SRCS
    vdec/parse/parse.c
    vdec/parse/h264parse.c
    vdec/parse/h265parse.c
    vdec/parse/mjpegparse.c
    vdec/parse/defaultparse.c)
add_executable(test_vdec vdec/test_vdec.c ${TEST_VDEC_PARSE_SRCS})
target_compile_definitions(test_vdec PRIVATE ${MPP_TEST_COMMON_DEFS})
target_link_libraries(test_vdec PRIVATE mpp)
target_include_directories(test_vdec PRIVATE ${MPP_INCLUDE_DIRS}
    "${CMAKE_CURRENT_SOURCE_DIR}/vdec/include")
add_test(NAME test_vdec COMMAND $<TARGET_FILE:test_vdec> --test api)

# Hardware-independent tests of the real shared PULL/BIND readout path.
find_package(Threads REQUIRED)
foreach(input_test test_vdec_input test_vdec_input_poll test_vdec_input_port)
    add_executable(${input_test} vdec/${input_test}.c)
    target_compile_definitions(${input_test} PRIVATE ${MPP_TEST_COMMON_DEFS})
    target_include_directories(${input_test} PRIVATE ${MPP_INCLUDE_DIRS}
        ${CMAKE_SOURCE_DIR}/mpi/vdec ${CMAKE_SOURCE_DIR}/al/vcodec/linlonv5v7/include)
    target_link_libraries(${input_test} PRIVATE Threads::Threads)
    target_link_options(${input_test} PRIVATE -Wl,--gc-sections)
    add_test(NAME ${input_test} COMMAND $<TARGET_FILE:${input_test}>)
    set_tests_properties(${input_test} PROPERTIES TIMEOUT 10)
endforeach()
target_sources(test_vdec_input_port PRIVATE ${CMAKE_SOURCE_DIR}/al/vcodec/linlonv5v7/linlonv5v7_mjpeg.c)

add_executable(test_vdec_output
    vdec/test_vdec_output.c
    ${CMAKE_SOURCE_DIR}/mpi/vdec/vdec_bufpool.c)
target_compile_definitions(test_vdec_output PRIVATE ${MPP_TEST_COMMON_DEFS})
target_include_directories(test_vdec_output PRIVATE ${MPP_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/mpi/vdec)
target_link_libraries(test_vdec_output PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
add_test(NAME test_vdec_output COMMAND $<TARGET_FILE:test_vdec_output>)
set_tests_properties(test_vdec_output PROPERTIES TIMEOUT 15)

add_executable(test_vdec_output_requirement vdec/test_vdec_output_requirement.c)
target_compile_definitions(test_vdec_output_requirement PRIVATE ${MPP_TEST_COMMON_DEFS})
target_include_directories(test_vdec_output_requirement PRIVATE ${MPP_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/al/vcodec/linlonv5v7/include)
target_link_options(test_vdec_output_requirement PRIVATE -Wl,--gc-sections)
add_test(NAME test_vdec_output_requirement COMMAND $<TARGET_FILE:test_vdec_output_requirement>)

add_executable(test_vdec_buffer_payload
    vdec/test_vdec_buffer_payload.c
    ${CMAKE_SOURCE_DIR}/al/vcodec/linlonv5v7/linlonv5v7_buffer.c)
target_include_directories(test_vdec_buffer_payload PRIVATE ${MPP_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/al/vcodec/linlonv5v7/include)
target_link_options(test_vdec_buffer_payload PRIVATE -Wl,--gc-sections)
add_test(NAME test_vdec_buffer_payload COMMAND $<TARGET_FILE:test_vdec_buffer_payload>)

# Hardware-only regression; intentionally not registered with CTest.
add_executable(test_vdec_backpressure vdec/test_vdec_backpressure.c)
target_compile_definitions(test_vdec_backpressure PRIVATE ${MPP_TEST_COMMON_DEFS})
target_link_libraries(test_vdec_backpressure PRIVATE mpp)
target_include_directories(test_vdec_backpressure PRIVATE ${MPP_INCLUDE_DIRS})

add_executable(test_mjpeg_zero_dri
    vdec/test_mjpeg_zero_dri.c
    ${CMAKE_SOURCE_DIR}/al/vcodec/linlonv5v7/linlonv5v7_mjpeg.c)
target_include_directories(test_mjpeg_zero_dri PRIVATE
    ${CMAKE_SOURCE_DIR}/al/vcodec/linlonv5v7/include)
add_test(NAME test_mjpeg_zero_dri COMMAND $<TARGET_FILE:test_mjpeg_zero_dri>)

# Hardware-only regression; intentionally not registered with CTest.
add_executable(test_vdec_resolution_change vdec/test_vdec_resolution_change.c ${TEST_VDEC_PARSE_SRCS})
target_compile_definitions(test_vdec_resolution_change PRIVATE ${MPP_TEST_COMMON_DEFS})
target_link_libraries(test_vdec_resolution_change PRIVATE mpp)
target_include_directories(test_vdec_resolution_change PRIVATE ${MPP_INCLUDE_DIRS}
    "${CMAKE_CURRENT_SOURCE_DIR}/vdec/include")

# Demo executables
add_executable(test_v2d test_v2d.c)
target_compile_definitions(test_v2d PRIVATE ${MPP_TEST_COMMON_DEFS})
target_link_libraries(test_v2d PRIVATE mpp)
target_include_directories(test_v2d PRIVATE ${MPP_INCLUDE_DIRS})

add_executable(test_v2d_draw test_v2d_draw.c)
target_compile_definitions(test_v2d_draw PRIVATE ${MPP_TEST_COMMON_DEFS})
target_link_libraries(test_v2d_draw PRIVATE mpp)
target_include_directories(test_v2d_draw PRIVATE ${MPP_INCLUDE_DIRS})

add_executable(test_v2d_blend test_v2d_blend.c)
target_compile_definitions(test_v2d_blend PRIVATE ${MPP_TEST_COMMON_DEFS})
target_link_libraries(test_v2d_blend PRIVATE mpp)
target_include_directories(test_v2d_blend PRIVATE ${MPP_INCLUDE_DIRS})

add_executable(test_v2d_mask test_v2d_mask.c)
target_compile_definitions(test_v2d_mask PRIVATE ${MPP_TEST_COMMON_DEFS})
target_link_libraries(test_v2d_mask PRIVATE mpp)
target_include_directories(test_v2d_mask PRIVATE ${MPP_INCLUDE_DIRS})

add_executable(test_v2d_boarder_fill test_v2d_boarder_fill.c)
target_compile_definitions(test_v2d_boarder_fill PRIVATE ${MPP_TEST_COMMON_DEFS})
target_link_libraries(test_v2d_boarder_fill PRIVATE mpp)
target_include_directories(test_v2d_boarder_fill PRIVATE ${MPP_INCLUDE_DIRS})

if(TARGET mpp_cpp)
    add_executable(test_vi_cpp test_vi_cpp.c)
    target_compile_definitions(test_vi_cpp PRIVATE ${MPP_TEST_COMMON_DEFS})
    target_link_libraries(test_vi_cpp PRIVATE mpp)
    target_include_directories(test_vi_cpp PRIVATE ${MPP_INCLUDE_DIRS})

    add_executable(test_vi_cpp_multi_output test_vi_cpp_multi_output.c)
    target_compile_definitions(test_vi_cpp_multi_output PRIVATE ${MPP_TEST_COMMON_DEFS})
    target_link_libraries(test_vi_cpp_multi_output PRIVATE mpp)
    target_include_directories(test_vi_cpp_multi_output PRIVATE ${MPP_INCLUDE_DIRS})
else()
    message(STATUS "mpp_cpp not available, skipping vi_cpp_demo and vi_cpp_multi_output_demo")
endif()

add_executable(test_vi_k1_cam test_vi_k1_cam.c)
target_compile_definitions(test_vi_k1_cam PRIVATE ${MPP_TEST_COMMON_DEFS})
target_link_libraries(test_vi_k1_cam PRIVATE mpp)
target_include_directories(test_vi_k1_cam PRIVATE ${MPP_INCLUDE_DIRS})

add_executable(test_vi_k3_cam test_vi_k3_cam.c)
target_compile_definitions(test_vi_k3_cam PRIVATE ${MPP_TEST_COMMON_DEFS})
target_link_libraries(test_vi_k3_cam PRIVATE mpp)
target_include_directories(test_vi_k3_cam PRIVATE ${MPP_INCLUDE_DIRS})

add_executable(test_vi_k3_cam_yuv test_vi_k3_cam_yuv.c)
target_compile_definitions(test_vi_k3_cam_yuv PRIVATE ${MPP_TEST_COMMON_DEFS})
target_link_libraries(test_vi_k3_cam_yuv PRIVATE mpp)
target_include_directories(test_vi_k3_cam_yuv PRIVATE ${MPP_INCLUDE_DIRS})

add_executable(test_vi_k1_ispbypass test_vi_k1_ispbypass.c)
target_compile_definitions(test_vi_k1_ispbypass PRIVATE ${MPP_TEST_COMMON_DEFS})
target_link_libraries(test_vi_k1_ispbypass PRIVATE mpp)
target_include_directories(test_vi_k1_ispbypass PRIVATE ${MPP_INCLUDE_DIRS})

add_executable(test_vi_isp_cam_api test_vi_isp_cam_api.c)
target_compile_definitions(test_vi_isp_cam_api PRIVATE ${MPP_TEST_COMMON_DEFS})
target_link_libraries(test_vi_isp_cam_api PRIVATE mpp)
target_include_directories(test_vi_isp_cam_api PRIVATE ${MPP_INCLUDE_DIRS})

# ROS2 ISP camera examples are built by the top-level build_ros2_examples
# target when BUILD_ROS2_EXAMPLES is AUTO/ON and ROS2 + colcon are available.

add_executable(test_vi_k1_offline_addr test_vi_k1_offline_addr.c)
target_compile_definitions(test_vi_k1_offline_addr PRIVATE ${MPP_TEST_COMMON_DEFS})
target_link_libraries(test_vi_k1_offline_addr PRIVATE mpp)
target_include_directories(test_vi_k1_offline_addr PRIVATE ${MPP_INCLUDE_DIRS})

set_tests_properties(test_multiproc PROPERTIES
    LABELS "slow;multiproc"
)

# Stream ownership tests use isolated stubs; no hardware or global SHM.
foreach(name test_sys_stream_ref test_vdec_stream_ref)
    add_executable(${name} ${name}.c)
    target_compile_definitions(${name} PRIVATE ${MPP_TEST_COMMON_DEFS})
    target_include_directories(${name} PRIVATE ${MPP_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/mpi/vdec)
    target_link_libraries(${name} PRIVATE pthread)
    target_link_options(${name} PRIVATE -Wl,--gc-sections)
    add_test(NAME ${name} COMMAND $<TARGET_FILE:${name}>)
endforeach()

# Hardware-only: run explicitly on K3, not through CTest.
add_executable(test_stream_vb_pipeline test_stream_vb_pipeline.c)
target_compile_definitions(test_stream_vb_pipeline PRIVATE ${MPP_TEST_COMMON_DEFS})
target_include_directories(test_stream_vb_pipeline PRIVATE ${MPP_INCLUDE_DIRS})
target_link_libraries(test_stream_vb_pipeline PRIVATE mpp dl pthread)
target_link_options(test_stream_vb_pipeline PRIVATE -Wl,--export-dynamic)

# Standalone implementation tests share the runtime logging core.
foreach(log_test test_venc_rgb_mapping test_venc_rgb_layout test_venc_userptr
        test_vdec_input test_vdec_input_poll test_vdec_input_port test_vdec_output
        test_vdec_output_requirement test_vdec_buffer_payload
        test_sys_stream_ref test_vdec_stream_ref)
    target_link_libraries(${log_test} PRIVATE utils Threads::Threads)
endforeach()

# Hardware-independent syslog transport and log-level regression.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(test_log_fixture log/test_log_fixture.c)
    target_include_directories(test_log_fixture PRIVATE ${MPP_INCLUDE_DIRS})
    target_link_libraries(test_log_fixture PRIVATE mpp)
    if(Python3_Interpreter_FOUND AND NOT CMAKE_CROSSCOMPILING)
        add_test(NAME test_log_syslog COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/log/test_log_syslog.py
            $<TARGET_FILE:test_log_fixture>)
        set_tests_properties(test_log_syslog PROPERTIES TIMEOUT 30)
    endif()
endif()

# AI / AO (audio). Hardware-independent: mpi/aio is linked with a scripted pcm
# backend (aio/fake) in place of the plugin loader, so the tests drive the
# "sound card" period by period and check every sample.
set(TEST_AIO_INCLUDE_DIRS
    ${MPP_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/mpi/aio
    ${CMAKE_SOURCE_DIR}/al/aio/include
    ${CMAKE_CURRENT_SOURCE_DIR}/aio
    ${CMAKE_CURRENT_SOURCE_DIR}/aio/fake)
set(TEST_AIO_CORE_SRCS
    ${CMAKE_SOURCE_DIR}/mpi/aio/ai.c
    ${CMAKE_SOURCE_DIR}/mpi/aio/ao.c
    ${CMAKE_SOURCE_DIR}/mpi/aio/aio_codec.c
    ${CMAKE_SOURCE_DIR}/mpi/aio/aio_common.c
    ${CMAKE_SOURCE_DIR}/mpi/aio/aio_dsp.c
    ${CMAKE_SOURCE_DIR}/mpi/aio/aio_event.c
    ${CMAKE_SOURCE_DIR}/mpi/aio/aio_ref.c
    ${CMAKE_SOURCE_DIR}/mpi/aio/aio_resample.c
    aio/fake/aio_fake_backend.c)
foreach(name test_aio_resample test_aio_ai test_aio_ao test_aio_concurrency test_aio_features test_aio_media)
    add_executable(${name} aio/${name}.c ${TEST_AIO_CORE_SRCS})
    target_compile_definitions(${name} PRIVATE ${MPP_TEST_COMMON_DEFS})
    target_include_directories(${name} PRIVATE ${TEST_AIO_INCLUDE_DIRS})
    target_link_libraries(${name} PRIVATE utils Threads::Threads m)
    add_test(NAME ${name} COMMAND $<TARGET_FILE:${name}>)
    set_tests_properties(${name} PROPERTIES TIMEOUT 120)
endforeach()

# In-process DSP unit tests: no pcm backend is involved.
add_executable(test_aio_codec aio/test_aio_codec.c
    ${CMAKE_SOURCE_DIR}/mpi/aio/aio_codec.c)
target_compile_definitions(test_aio_codec PRIVATE ${MPP_TEST_COMMON_DEFS})
target_include_directories(test_aio_codec PRIVATE ${TEST_AIO_INCLUDE_DIRS})
target_link_libraries(test_aio_codec PRIVATE utils m)
add_test(NAME test_aio_codec COMMAND $<TARGET_FILE:test_aio_codec>)
set_tests_properties(test_aio_codec PROPERTIES TIMEOUT 120)

add_executable(test_aio_dsp aio/test_aio_dsp.c
    ${CMAKE_SOURCE_DIR}/mpi/aio/aio_dsp.c)
target_compile_definitions(test_aio_dsp PRIVATE ${MPP_TEST_COMMON_DEFS})
target_include_directories(test_aio_dsp PRIVATE ${TEST_AIO_INCLUDE_DIRS})
target_link_libraries(test_aio_dsp PRIVATE m)
add_test(NAME test_aio_dsp COMMAND $<TARGET_FILE:test_aio_dsp>)
set_tests_properties(test_aio_dsp PROPERTIES TIMEOUT 120)

# Allocation / thread-creation failures on the enable paths, and a device lost
# while a channel is being enabled. The implementation is compiled into the
# test so that calloc and pthread_mutex_lock can be intercepted.
add_executable(test_aio_alloc aio/test_aio_alloc.c aio/fake/aio_fake_backend.c)
target_compile_definitions(test_aio_alloc PRIVATE ${MPP_TEST_COMMON_DEFS})
target_include_directories(test_aio_alloc PRIVATE ${TEST_AIO_INCLUDE_DIRS})
target_link_libraries(test_aio_alloc PRIVATE utils Threads::Threads m)
add_test(NAME test_aio_alloc COMMAND $<TARGET_FILE:test_aio_alloc>)
set_tests_properties(test_aio_alloc PROPERTIES TIMEOUT 60)

# Hardware-only: needs a sound card and the ALSA plugin; intentionally not
# registered with CTest. See the usage at the top of the source file.
add_executable(test_aio_hw aio/test_aio_hw.c)
target_compile_definitions(test_aio_hw PRIVATE ${MPP_TEST_COMMON_DEFS})
target_include_directories(test_aio_hw PRIVATE ${MPP_INCLUDE_DIRS})
target_link_libraries(test_aio_hw PRIVATE mpp Threads::Threads m)

# Plugins are no longer installed as a build side effect, so point the loader
# at this build tree (MPP_PLUGIN_DIR, see al/module.c). Otherwise CTest would
# silently exercise whatever plugin copies happen to be in /usr/lib.
get_property(mpp_ctest_names DIRECTORY PROPERTY TESTS)
if(mpp_ctest_names)
    set_property(TEST ${mpp_ctest_names} APPEND PROPERTY ENVIRONMENT
        "MPP_PLUGIN_DIR=${CMAKE_BINARY_DIR}/lib"
    )
endif()
