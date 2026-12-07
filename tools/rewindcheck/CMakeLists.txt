# titan-rewindcheck: measures rewind audio against the forward audio played backwards (issue #15).
add_executable(titan-rewindcheck rewindcheck.cpp)
target_link_libraries(titan-rewindcheck PRIVATE ymir-core)
target_compile_features(titan-rewindcheck PRIVATE cxx_std_20)
