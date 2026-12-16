# ============================================================
# mpi/mux  →  mpp_mux (OBJECT, aggregated into libspacemit_mpp.so)
# ============================================================

set(MUX_SRCS
    mux.c
    mux_socket.c
    adapter/mux_rtsp.c
    mux_rtsp_tx.c
    mux_writer.c
    adapter/mux_mp4.c
    adapter/mux_ts.c
    mux_file.c
    adapter/mux_rtmp.c
)

add_library(mpp_mux OBJECT ${MUX_SRCS})
target_link_libraries(mpp_mux PRIVATE ms_media)

target_include_directories(mpp_mux
    PUBLIC
        ${MPP_INCLUDE_DIRS}
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        # Share the RTMP session and socket helpers with DEMUX.
        ${CMAKE_SOURCE_DIR}/mpi/demux
)

install(FILES
    "${CMAKE_SOURCE_DIR}/include/mux/mux_api.h"
    "${CMAKE_SOURCE_DIR}/include/mux/mux_type.h"
    DESTINATION "${MPP_INSTALL_INCLUDEDIR}/mux"
    OPTIONAL
)
