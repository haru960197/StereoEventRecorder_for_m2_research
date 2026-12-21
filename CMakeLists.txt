cmake_minimum_required(VERSION 3.5)

project(stereo_event_recorder)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(THREADS_PREFER_PTHREAD_FLAG ON)

find_package(Threads REQUIRED)
find_package(MetavisionHAL REQUIRED)
find_package(MetavisionSDK COMPONENTS base REQUIRED)

add_executable(stereo_event_recorder
    main.cpp
    recording_config.hpp
    evt3_sync_utils.hpp
    hot_pixel_mask.hpp
    net_protocol.hpp
)
target_link_libraries(stereo_event_recorder PRIVATE
    Metavision::HAL
    Metavision::HAL_discovery
    MetavisionSDK::base
    Threads::Threads
)

include(CTest)
if(BUILD_TESTING)
    add_executable(test_stereo_recorder
        tests/test_stereo_recorder.cpp
        recording_config.hpp
        evt3_sync_utils.hpp
        hot_pixel_mask.hpp
        net_protocol.hpp
    )
    target_include_directories(test_stereo_recorder PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(test_stereo_recorder PRIVATE Threads::Threads)
    add_test(NAME stereo_recorder_tests COMMAND test_stereo_recorder)
endif()
