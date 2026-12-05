# Test tools for Titan's clean-room firmware (firmware/README.md).
add_executable(fwrun fwrun.cpp)
target_link_libraries(fwrun PRIVATE ymir-core stb::stb)
target_compile_features(fwrun PRIVATE cxx_std_20)
