# CrossLink ASIO (ULAC-256): user-mode ASIO driver on the SHM bus v2 (Windows x64)
add_library(CrossLinkAsioV2 SHARED cl_asio_bridge.cpp cl_asio_bridge.def)
target_include_directories(CrossLinkAsioV2 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(CrossLinkAsioV2 PRIVATE avrt winmm advapi32 user32 ole32)
target_compile_options(CrossLinkAsioV2 PRIVATE ${CL_WARN})
# static CRT: the DLL is loaded into any ASIO host process, it must not depend on the VC++ redistributable
set_property(TARGET CrossLinkAsioV2 PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set_target_properties(CrossLinkAsioV2 PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR} LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
