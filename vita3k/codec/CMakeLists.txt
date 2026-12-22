add_library(
    codec
    STATIC
    include/codec/state.h
    include/codec/types.h
    src/atrac9.cpp
    src/decoder.cpp
    src/aac.cpp
    src/h264.cpp
    src/mjpeg.cpp
    src/mp3.cpp
    src/pcm.cpp
    src/player.cpp
)

target_include_directories(codec PUBLIC include)
target_link_libraries(codec PRIVATE ffmpeg libatrac9 util)

if(NOT ANDROID)
    add_executable(
        codec-tests
        tests/bit_writer.h
        tests/h264_tests.cpp
        tests/media.h
        tests/mjpeg_tests.cpp
        tests/mp3_tests.cpp
        tests/player_tests.cpp
    )

    target_link_libraries(codec-tests PRIVATE codec ffmpeg googletest util)
    add_test(NAME codec COMMAND codec-tests)
endif()
