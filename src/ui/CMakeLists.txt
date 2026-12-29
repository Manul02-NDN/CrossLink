add_library(crosslink_ui_core STATIC cl_ui.cpp cl_matrix_canvas.cpp)
target_include_directories(crosslink_ui_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(crosslink_ui_core PUBLIC crosslink_engine)
target_compile_options(crosslink_ui_core PRIVATE ${CL_WARN})

if(APPLE)
    enable_language(OBJCXX)
    add_executable(CrossLinkStudio MACOSX_BUNDLE mac/cl_mac_app.mm)
    target_link_libraries(CrossLinkStudio PRIVATE crosslink_ui_core "-framework Cocoa" "-framework CoreText" "-framework CoreGraphics")
    target_compile_options(CrossLinkStudio PRIVATE -fobjc-arc ${CL_WARN})
    set_target_properties(CrossLinkStudio PROPERTIES
        OUTPUT_NAME "CrossLink Studio"
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
        MACOSX_BUNDLE_BUNDLE_NAME "CrossLink Studio"
        MACOSX_BUNDLE_GUI_IDENTIFIER "com.crosslink.studio.v2"
        MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION}
        MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION})
elseif(WIN32)
    add_executable(CrossLinkStudio WIN32 win/cl_win_app.cpp ${CMAKE_SOURCE_DIR}/assets/icons/CrossLinkStudio.rc)
    target_link_libraries(CrossLinkStudio PRIVATE crosslink_ui_core d2d1 dwrite user32 gdi32 shcore shell32 comdlg32 ole32)
    target_link_options(CrossLinkStudio PRIVATE /ENTRY:mainCRTStartup)
    target_compile_options(CrossLinkStudio PRIVATE ${CL_WARN})
    set_target_properties(CrossLinkStudio PROPERTIES OUTPUT_NAME "CrossLinkStudio" RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
endif()
