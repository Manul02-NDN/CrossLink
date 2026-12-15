# CrossLinkAudio.driver - CoreAudio AudioServerPlugIn bundle (installed by scripts/install_macos_driver.sh, never by the build)
add_library(CrossLinkAudio MODULE CrossLinkAudio.cpp)
target_include_directories(CrossLinkAudio PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_compile_options(CrossLinkAudio PRIVATE ${CL_WARN} -fvisibility=hidden)
target_link_libraries(CrossLinkAudio PRIVATE "-framework CoreAudio" "-framework CoreFoundation")
configure_file(Info.plist.in ${CMAKE_CURRENT_BINARY_DIR}/Info.plist @ONLY)
set_target_properties(CrossLinkAudio PROPERTIES
    BUNDLE TRUE
    BUNDLE_EXTENSION driver
    OUTPUT_NAME CrossLinkAudio
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    MACOSX_BUNDLE_INFO_PLIST ${CMAKE_CURRENT_BINARY_DIR}/Info.plist)
# ad-hoc signature (coreaudiod loads ad-hoc signed plug-ins); a Developer ID can replace it at packaging time
add_custom_command(TARGET CrossLinkAudio POST_BUILD
    COMMAND cp ${CMAKE_CURRENT_BINARY_DIR}/Info.plist $<TARGET_BUNDLE_CONTENT_DIR:CrossLinkAudio>/Info.plist
    COMMAND codesign --force --sign - --timestamp=none $<TARGET_BUNDLE_DIR:CrossLinkAudio>
    VERBATIM)
