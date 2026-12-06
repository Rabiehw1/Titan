# titan-rcompare: compares the Direct3D 12 VDP renderer against the software
# renderer frame by frame (tools/rcompare/rcompare.cpp). On platforms without
# Direct3D 12 it only supports --reference sw (a determinism self-check).
add_executable(titan-rcompare rcompare.cpp)
target_link_libraries(titan-rcompare PRIVATE ymir-core stb::stb)
target_compile_features(titan-rcompare PRIVATE cxx_std_20)
if (WIN32)
    target_link_libraries(titan-rcompare PRIVATE d3d12 dxgi)
endif ()
