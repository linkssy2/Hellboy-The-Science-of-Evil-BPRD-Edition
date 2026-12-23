# Two disposable clients exercise the same guest dispatch and socket stack as Hellboy.
set(rex third_party/rexliveless)
add_executable(hellboy_coop_test EXCLUDE_FROM_ALL tools/test_rexliveless_coop.cpp
    ${rex}/src/guest.cpp ${rex}/src/enumerator.cpp ${rex}/src/net.cpp ${rex}/src/xam_live.cpp
    ${rex}/src/live_sessions.cpp ${rex}/src/live_stats.cpp ${rex}/src/live_storage.cpp
    ${rex}/src/server_backend.cpp ${rex}/src/http.cpp ${rex}/src/mock_backend.cpp)
target_include_directories(hellboy_coop_test PRIVATE sdk/runtime
    ${rex}/src ${rex}/include ${rex}/third_party ${imgui_SOURCE_DIR})
target_compile_options(hellboy_coop_test PRIVATE -UNDEBUG)
target_compile_definitions(hellboy_coop_test PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(hellboy_coop_test PRIVATE ws2_32 iphlpapi winhttp)
