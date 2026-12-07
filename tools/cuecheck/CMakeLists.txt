# titan-cuecheck: loads a CUE sheet and prints the track layout and a per-sector marker.
# check_cue_layouts.py builds synthetic BIN/CUE images (ImgBurn, Redump, PREGAP/INDEX 00 mixes) and checks the
# loader's frame addresses against the Red Book layout using this tool.
add_executable(titan-cuecheck cuecheck.cpp)
target_link_libraries(titan-cuecheck PRIVATE ymir-core)
target_compile_features(titan-cuecheck PRIVATE cxx_std_20)
