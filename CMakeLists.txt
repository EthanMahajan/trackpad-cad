cmake_minimum_required(VERSION 3.24)
project(TrackpadCAD VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
include(CTest)

add_library(trackpad_frames INTERFACE)
target_include_directories(trackpad_frames INTERFACE src)

add_library(cad_gestures OBJECT src/gesture_engine.cpp)
target_link_libraries(cad_gestures PUBLIC trackpad_frames)

add_executable(gesture-replay src/replay.cpp)
target_link_libraries(gesture-replay PRIVATE cad_gestures)

if(WIN32)
    add_executable(trackpad-probe WIN32 src/probe.cpp src/raw_touchpad.cpp)
    target_compile_definitions(trackpad-probe PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(trackpad-probe PRIVATE trackpad_frames user32 gdi32 hid shell32)
    if(MSVC)
        target_compile_options(trackpad-probe PRIVATE /W4 /permissive-)
    else()
        target_compile_options(trackpad-probe PRIVATE -Wall -Wextra -Wpedantic)
        target_link_options(trackpad-probe PRIVATE -municode)
    endif()

    add_library(fusion-navigation SHARED src/windows_navigation.cpp src/raw_touchpad.cpp)
    set_property(TARGET fusion-navigation PROPERTY OUTPUT_NAME fusion-navigation-recovery)
    target_compile_definitions(fusion-navigation PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(fusion-navigation PRIVATE cad_gestures user32 comctl32 hid)
    if(MSVC)
        target_compile_options(fusion-navigation PRIVATE /W4 /permissive-)
    else()
        target_compile_options(fusion-navigation PRIVATE -Wall -Wextra -Wpedantic)
        set_property(TARGET fusion-navigation PROPERTY PREFIX "")
    endif()
    install(TARGETS trackpad-probe gesture-replay RUNTIME DESTINATION .)
    install(TARGETS fusion-navigation RUNTIME DESTINATION TrackpadCAD)
    install(DIRECTORY integrations/fusion/TrackpadCAD/ DESTINATION TrackpadCAD
            FILES_MATCHING PATTERN "*.py" PATTERN "*.manifest" PATTERN "*.json"
            PATTERN "__pycache__" EXCLUDE)
    install(FILES README.md LICENSE DESTINATION .)
    install(FILES docs/fusion.md docs/solidworks.md docs/development-log.md DESTINATION docs)

    option(TRACKPADCAD_BUILD_SOLIDWORKS "Build the experimental SOLIDWORKS COM add-in" OFF)
    if(TRACKPADCAD_BUILD_SOLIDWORKS)
        if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
            message(FATAL_ERROR "The SOLIDWORKS integration requires a 64-bit build.")
        endif()
        set(SOLIDWORKS_API_DIR "$ENV{ProgramFiles}/SOLIDWORKS Corp/SOLIDWORKS"
            CACHE PATH "Directory containing the installed SOLIDWORKS interop assemblies")
        set(solidworks_csc "$ENV{WINDIR}/Microsoft.NET/Framework64/v4.0.30319/csc.exe")
        set(solidworks_model_api "${SOLIDWORKS_API_DIR}/SolidWorks.Interop.sldworks.dll")
        set(solidworks_addin_api "${SOLIDWORKS_API_DIR}/SolidWorks.Interop.swpublished.dll")
        foreach(requirement IN ITEMS "${solidworks_csc}" "${solidworks_model_api}" "${solidworks_addin_api}")
            if(NOT EXISTS "${requirement}")
                message(FATAL_ERROR "SOLIDWORKS build dependency not found: ${requirement}")
            endif()
        endforeach()
        set(solidworks_source "${CMAKE_CURRENT_SOURCE_DIR}/integrations/solidworks/TrackpadAddIn.cs")
        set(solidworks_settings "${CMAKE_CURRENT_SOURCE_DIR}/integrations/solidworks/NavigationSettings.cs")
        set(solidworks_orbit "${CMAKE_CURRENT_SOURCE_DIR}/integrations/solidworks/SolidWorksOrbit.cs")
        cmake_path(NATIVE_PATH solidworks_source solidworks_source_native)
        cmake_path(NATIVE_PATH solidworks_settings solidworks_settings_native)
        cmake_path(NATIVE_PATH solidworks_orbit solidworks_orbit_native)
        set(solidworks_output "${CMAKE_CURRENT_BINARY_DIR}/SolidWorks/$<CONFIG>")
        set(solidworks_addin "${solidworks_output}/TrackpadCAD.SolidWorks.dll")
        set(solidworks_bridge "${solidworks_output}/trackpad-navigation.dll")
        add_custom_command(OUTPUT "${solidworks_addin}" "${solidworks_bridge}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${solidworks_output}"
            COMMAND "${solidworks_csc}" /nologo /warnaserror+ /define:TRACE /optimize+
                    /target:library /platform:x64 "/out:${solidworks_addin}"
                    "/reference:${solidworks_model_api},System.Windows.Forms.dll,System.Drawing.dll"
                    "/link:${solidworks_addin_api}" "${solidworks_source_native}" "${solidworks_settings_native}"
                    "${solidworks_orbit_native}"
            COMMAND "${CMAKE_COMMAND}" -E copy "$<TARGET_FILE:fusion-navigation>" "${solidworks_bridge}"
            DEPENDS fusion-navigation "${solidworks_source}" "${solidworks_settings}" "${solidworks_orbit}"
                    "${solidworks_model_api}" "${solidworks_addin_api}"
            VERBATIM)
        add_custom_target(solidworks-addin ALL DEPENDS "${solidworks_addin}" "${solidworks_bridge}")
        install(FILES "${solidworks_addin}" "${solidworks_bridge}" DESTINATION SolidWorks)
        install(FILES integrations/solidworks/Install-DevelopmentAddIn.ps1 DESTINATION SolidWorks)
    endif()
endif()

if(BUILD_TESTING)
    if(WIN32)
        add_executable(camera-wakeup-tests tests/camera_wakeup.cpp)
        target_link_libraries(camera-wakeup-tests PRIVATE trackpad_frames user32)
        add_test(NAME camera-wakeup COMMAND camera-wakeup-tests)
    endif()
    add_executable(frame-tests tests/frames.cpp)
    target_link_libraries(frame-tests PRIVATE trackpad_frames)
    add_test(NAME touchpad-frames COMMAND frame-tests)
    add_executable(gesture-tests tests/gestures.cpp)
    target_link_libraries(gesture-tests PRIVATE cad_gestures)
    add_test(NAME navigation-gestures COMMAND gesture-tests)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME fusion-camera-math COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/camera_math_test.py")
    endif()
endif()
