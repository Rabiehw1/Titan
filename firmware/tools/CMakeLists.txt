# Test tools for Titan's clean-room firmware (firmware/README.md).
add_executable(fwrun fwrun.cpp)
target_link_libraries(fwrun PRIVATE ymir-core stb::stb)
target_compile_features(fwrun PRIVATE cxx_std_20)

add_executable(fwcompat EXCLUDE_FROM_ALL fwcompat.cpp)
target_link_libraries(fwcompat PRIVATE ymir-core)
target_compile_features(fwcompat PRIVATE cxx_std_20)
