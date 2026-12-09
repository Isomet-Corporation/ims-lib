# Hardware-in-the-loop tests: run by hand against a real iMS system (see README.md).
#
# Not registered with ctest on purpose, so `ctest` and CI never run them.
#
# The executable links the white-box static copy of the library (ims_testable), because the
# protocol tests need library internals.  The public-API tests (hil_public_*.cpp) include only
# the installed public headers, so they exercise the library exactly as an application does.

add_executable(ims_hil_tests
    hil_main.cpp
    HilConfig.cpp
    HilSystem.cpp
    RawLink.cpp
    hil_public_api.cpp
    hil_public_bulk.cpp
    hil_wire_v2.cpp
    hil_library_link.cpp
    hil_interactive.cpp
)

# Windows: the hardware database and default settings are Win32 resources looked up in the
# module containing the code, so they are linked into the executable (as for the unit tests)
if(WIN32)
    target_sources(ims_hil_tests PRIVATE ${api_db_resource})
    # Raw TCP client for the wire-level tests (Boost.Asio)
    target_link_libraries(ims_hil_tests PRIVATE ws2_32 mswsock)
    target_compile_definitions(ims_hil_tests PRIVATE _WIN32_WINNT=0x0A00)
endif()

target_include_directories(ims_hil_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(ims_hil_tests PRIVATE ims_testable GTest::gtest)
