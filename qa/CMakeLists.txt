cmake_minimum_required(VERSION 3.15)
project(laser_test LANGUAGES CXX)
include(CTest)
find_package(Threads REQUIRED)
set(src ../src)
# Deliberately use a closed list. No device managers, discovery, audio backend
# or real USB library can be reached from the test worker.
add_executable(laser-test-worker
    main.cpp Plugin.cpp ${src}/plugin/PluginController.cpp ${src}/plugin/PluginRegistry.cpp
    Usb.cpp Audio.cpp Network.cpp Idn.cpp
    ${src}/idn/IdnController.cpp ../libs/helios_dac/sdk/cpp/idn/idn.cpp
    ${src}/net/NetService.cpp
    ${src}/EtherDream/EtherDreamController.cpp ${src}/EtherDream/EtherDreamCommand.cpp
    ${src}/EtherDream/EtherDreamResponse.cpp
    ${src}/lasercubenet/LaserCubeNetController.cpp ${src}/lasercubenet/LaserCubeNetControllerInfo.cpp
    ${src}/lasercubenet/LaserCubeNetStatus.cpp
    ${src}/liberaprotocol/LiberaProtocolController.cpp
    ../libs/libera-protocol/src/Codec.cpp ../libs/libera-protocol/src/Receiver.cpp
    ../libs/libera-protocol/src/Sender.cpp
    ${src}/core/BufferEstimator.cpp ${src}/core/ByteBuffer.cpp
    ${src}/core/FrameScheduler.cpp ${src}/core/LaserController.cpp
    ${src}/core/LaserControllerStreaming.cpp ${src}/core/PointStreamFramer.cpp
    ${src}/log/Log.cpp ${src}/usb/LibusbSafe.cpp
    ${src}/helios/HeliosController.cpp ${src}/lasercubeusb/LaserCubeUsbController.cpp
    ${src}/avb/AvbController.cpp ${src}/avb/AvbDeviceRuntime.cpp)
target_include_directories(laser-test-worker PRIVATE ../include ../src
    ../libs/helios_dac/sdk/cpp ../libs/asio/include ../libs/libera-protocol/include)
set_target_properties(laser-test-worker PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED YES)
target_link_libraries(laser-test-worker PRIVATE Threads::Threads)
target_compile_definitions(laser-test-worker PRIVATE LIBERA_QA_LOOPBACK)
if(MSVC)
    target_compile_options(laser-test-worker PRIVATE /bigobj /utf-8)
endif()
if(WIN32)
    target_sources(laser-test-worker PRIVATE ../libs/helios_dac/sdk/cpp/idn/plt-windows.cpp)
    target_link_libraries(laser-test-worker PRIVATE winmm ws2_32)
    target_compile_definitions(laser-test-worker PRIVATE _WIN32_WINNT=0x0A00 NOMINMAX)
else()
    target_sources(laser-test-worker PRIVATE ../libs/helios_dac/sdk/cpp/idn/plt-posix.cpp)
endif()
# In the ofxLaser host checkout the NDI driver lives alongside Libera.
set(host "${CMAKE_CURRENT_SOURCE_DIR}/../../../src")
if(EXISTS "${host}/ndi/NdiController.cpp")
    target_compile_definitions(laser-test-worker PRIVATE LIBERA_QA_NDI)
    target_include_directories(laser-test-worker PRIVATE "${host}")
    target_sources(laser-test-worker PRIVATE Ndi.cpp "${host}/ndi/NdiController.cpp"
        "${host}/ndi/NdiOutputConfiguration.cpp" "${host}/video/StrokeRasterizer.cpp")
    set(videoDriver ndi)
endif()
foreach(driver ${videoDriver} helios lasercube-usb avb lasercube-net etherdream libera libera-raw idn plugin plugin-frame)
    add_test(NAME qa-${driver} COMMAND laser-test-worker ${driver} 30000 650 123 clean)
    set_tests_properties(qa-${driver} PROPERTIES TIMEOUT 10)
endforeach()

# A low-rate smoke test can miss a redundant ACK timeout or TCP writes
# that consume a significant fraction of the entire frame interval.
foreach(driver lasercube-net libera libera-raw)
    add_test(NAME qa-${driver}-60000 COMMAND laser-test-worker ${driver} 60000 3000 123 clean)
    set_tests_properties(qa-${driver}-60000 PROPERTIES TIMEOUT 10 LABELS timing)
endforeach()

# The CLI checks the *kind* of failure and continued delivery. A worker
# crash or a different error must never satisfy a negative test.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND AND NOT CMAKE_CROSSCOMPILING)
    foreach(pair helios:blanking lasercube-usb:disconnect etherdream:corrupt idn:reorder avb:stall)
        string(REPLACE ":" ";" parts "${pair}")
        list(GET parts 0 driver)
        list(GET parts 1 fault)
        add_test(NAME qa-${driver}-${fault} COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/laser_test.py" run --build "$<TARGET_FILE_DIR:laser-test-worker>"
            --out "${CMAKE_CURRENT_BINARY_DIR}/negative" --driver ${driver} --scenario ${fault} --duration 1s)
        set_tests_properties(qa-${driver}-${fault} PROPERTIES TIMEOUT 20)
    endforeach()
endif()
