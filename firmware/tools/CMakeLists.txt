# Test tools for Titan's clean-room firmware (firmware/README.md).
add_executable(fwrun fwrun.cpp)
target_link_libraries(fwrun PRIVATE ymir-core stb::stb)
target_compile_features(fwrun PRIVATE cxx_std_20)

if (Titan_IPL_HASH)
    set(session_dir "${CMAKE_CURRENT_LIST_DIR}/../../apps/ymir-sdl3/src/app")
    add_executable(watch-test EXCLUDE_FROM_ALL ../tests/watch.cpp "${session_dir}/session.cpp")
    target_include_directories(watch-test PRIVATE "${session_dir}")
    target_link_libraries(watch-test PRIVATE ymir-core)
    target_compile_definitions(watch-test PRIVATE Titan_IPL_HASH="${Titan_IPL_HASH}")
    target_compile_features(watch-test PRIVATE cxx_std_20)
endif ()
