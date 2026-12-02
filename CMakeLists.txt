cmake_minimum_required(VERSION 3.24)
project(SmartShelf VERSION 2.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

# SDK paths (build.ps1 passes these):
#   -DCMAKE_PREFIX_PATH=<Qt>/msvc2022_64
#   -DOpenCV_DIR=<opencv>/build
#   -DOpenVINO_DIR=<openvino>/runtime/cmake
find_package(Qt6 6.5 REQUIRED COMPONENTS Widgets Network SerialPort)
find_package(OpenCV REQUIRED COMPONENTS core imgproc imgcodecs videoio)
find_package(OpenVINO REQUIRED COMPONENTS Runtime)

add_executable(SmartShelf
    src/main.cpp
    src/common.h src/common.cpp
    src/camera.h src/camera.cpp
    src/gas_monitor.h src/gas_monitor.cpp
    src/detector.h src/detector.cpp
    src/object_check.h src/object_check.cpp
    src/http.h src/http.cpp
    src/upload_worker.h src/upload_worker.cpp
    src/scanner.h src/scanner.cpp
    src/main_window.h src/main_window.cpp
    src/customer_view.h src/customer_view.cpp
    src/theme.h
    assets/assets.qrc
)

target_link_libraries(SmartShelf PRIVATE
    Qt6::Widgets Qt6::Network Qt6::SerialPort
    ${OpenCV_LIBS}
    openvino::runtime
)

if(MSVC)
    target_compile_options(SmartShelf PRIVATE /W4 /permissive- /utf-8 /EHsc /Zc:__cplusplus)
    target_compile_definitions(SmartShelf PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
    # keep a .pdb in Release so the VS Code debugger (F5) can set breakpoints
    target_compile_options(SmartShelf PRIVATE $<$<CONFIG:Release>:/Zi>)
    target_link_options(SmartShelf PRIVATE $<$<CONFIG:Release>:/DEBUG /OPT:REF /OPT:ICF>)
endif()

# console app on purpose, status lines print to the console like the python version

# copy Qt (windeployqt), OpenCV and OpenVINO DLLs next to the exe so bin/ runs
if(WIN32)
    get_target_property(_qmake Qt6::qmake IMPORTED_LOCATION)
    get_filename_component(_qt_bin "${_qmake}" DIRECTORY)
    find_program(WINDEPLOYQT windeployqt HINTS "${_qt_bin}")
    if(WINDEPLOYQT)
        add_custom_command(TARGET SmartShelf POST_BUILD
            COMMAND "${WINDEPLOYQT}" --no-translations --no-compiler-runtime
                    "$<IF:$<CONFIG:Debug>,--debug,--release>" "$<TARGET_FILE:SmartShelf>"
            COMMENT "Deploying Qt runtime")
    endif()

    # VC++ runtime (msvcp140.dll, vcruntime140*.dll, ...) next to the exe
    set(CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS_SKIP TRUE)
    include(InstallRequiredSystemLibraries)
    if(CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS)
        add_custom_command(TARGET SmartShelf POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS} $<TARGET_FILE_DIR:SmartShelf>
            COMMENT "Copying the Visual C++ runtime")
    else()
        message(WARNING "Visual C++ runtime DLLs not found; the Mini PC will need the VC++ Redistributable")
    endif()

    # runtime DLLs of the imported targets (opencv world, openvino runtime)
    add_custom_command(TARGET SmartShelf POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_RUNTIME_DLLS:SmartShelf> $<TARGET_FILE_DIR:SmartShelf>
        COMMAND_EXPAND_LISTS)

    # openvino loads its CPU plugin + TBB at runtime, so copy the whole bin folder
    if(DEFINED OPENVINO_BIN_DIR AND EXISTS "${OPENVINO_BIN_DIR}")
        add_custom_command(TARGET SmartShelf POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_directory "${OPENVINO_BIN_DIR}" $<TARGET_FILE_DIR:SmartShelf>)
    endif()
    if(DEFINED OPENVINO_TBB_DIR AND EXISTS "${OPENVINO_TBB_DIR}")
        add_custom_command(TARGET SmartShelf POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_directory "${OPENVINO_TBB_DIR}" $<TARGET_FILE_DIR:SmartShelf>)
    endif()
endif()
