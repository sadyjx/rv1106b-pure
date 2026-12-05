cmake_minimum_required(VERSION 3.10)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(SDK_PATH "/home/yjx/rv1106b/rv1106_1103-sdk")

set(CMAKE_C_COMPILER "${SDK_PATH}/tools/linux/toolchain/arm-rockchip831-linux-uclibcgnueabihf/bin/arm-rockchip831-linux-uclibcgnueabihf-gcc")
set(CMAKE_CXX_COMPILER "${SDK_PATH}/tools/linux/toolchain/arm-rockchip831-linux-uclibcgnueabihf/bin/arm-rockchip831-linux-uclibcgnueabihf-g++")

project(rv1106b_rtsp_yolov5)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Choose the type of build, options are: Debug Release RelWithDebInfo MinSizeRel." FORCE)
endif()

set(PROJECT_SRC_DIR ${CMAKE_SOURCE_DIR}/project)

set(LIB_DIR ${CMAKE_CURRENT_SOURCE_DIR}/lib)

# rtmp：默认编进并链 librtmp。是否推流仍由配置 enable_rtmp / 协议 0x0208 决定。
option(RV1106_ENABLE_RTMP "Link librtmp and push H264" ON)
# 摄像头扫描会调用 /userdata/nmap。默认编进，和裁剪前一样。
option(RV1106_ENABLE_NETSCAN "Compile the nmap camera scanner" ON)

if(RV1106_ENABLE_RTMP)
    set(RTMP_ROOT ${LIB_DIR}/rtmpdump)
    set(RTMP_INCLUDE_DIR ${RTMP_ROOT}/include)
    find_library(RTMP_LIB NAMES librtmp.a rtmp PATHS ${RTMP_ROOT}/lib)
endif()

# serial
set(SERIAL_ROOT ${LIB_DIR}/serial)
set(SERIAL_INCLUDE_DIR ${SERIAL_ROOT}/include)
find_library(SERIAL_LIB NAMES libserial.a serial PATHS ${SERIAL_ROOT}/lib)

# libhv for tcp server
set(HV_ROOT ${LIB_DIR}/libhv)
set(HV_INCLUDE_DIR ${HV_ROOT}/include)
find_library(HV_LIB NAMES libhv_static.a hv PATHS ${HV_ROOT}/lib)

# ========== Mosquitto ==========
set(MQTT_ROOT ${LIB_DIR}/mosquitto)
set(MOSQUITTO_INCLUDE_DIR ${MQTT_ROOT}/include)

find_library(MOSQUITTO_LIB NAMES libmosquitto.a mosquitto PATHS ${MQTT_ROOT}/lib)

message(STATUS "Found Mosquitto: ${MOSQUITTO_LIB}")

# OpenSSL 1.1：默认静态链仓库 lib/ 里的 libssl.a / libcrypto.a（1.1.1b，不依赖 zlib）。
# 老 SDK（5.10.209）的 rootfs 没有 libssl / libcrypto / libz 共享库，静态链接后镜像不必再带这几个库。
# 新 SDK rootfs 自带 OpenSSL 1.1.1h 共享库，要缩小主程序可以 -DRV1106_OPENSSL_STATIC=OFF 改链共享库。
set(RV1106_BOARD_LIB "/home/yjx/rv1106b/sdk_new/sysdrv/out/rootfs_uclibc_rv1103b/lib")
option(RV1106_OPENSSL_STATIC "Link OpenSSL statically from lib/" ON)
if(RV1106_OPENSSL_STATIC)
    # lib/ 里 .a 和 .so 都有，写全路径，免得 find_library 挑到 .so。
    set(SSL_LIB ${LIB_DIR}/libssl.a)
    set(CRYPTO_LIB ${LIB_DIR}/libcrypto.a)
    if(NOT EXISTS ${SSL_LIB} OR NOT EXISTS ${CRYPTO_LIB})
        message(FATAL_ERROR "static libssl/libcrypto not found under ${LIB_DIR}")
    endif()
    message(STATUS "OpenSSL static: ${SSL_LIB} ${CRYPTO_LIB}")
else()
    # 板上 rootfs 的 OpenSSL 1.1 共享库（SONAME libssl.so.1.1 / libcrypto.so.1.1）。
    find_library(SSL_LIB NAMES ssl PATHS ${RV1106_BOARD_LIB} NO_DEFAULT_PATH)
    find_library(CRYPTO_LIB NAMES crypto PATHS ${RV1106_BOARD_LIB} NO_DEFAULT_PATH)
    if(NOT SSL_LIB OR NOT CRYPTO_LIB)
        message(FATAL_ERROR "board libssl/libcrypto not found under ${RV1106_BOARD_LIB}")
    endif()
    message(STATUS "OpenSSL shared: ${SSL_LIB} ${CRYPTO_LIB}")
endif()

# ========== End of Mosquitto ==========

link_directories(${CMAKE_CURRENT_SOURCE_DIR}/lib)

set(CMAKE_INSTALL_RPATH "$ORIGIN/lib")
add_definitions(-DRV1106_1103)

# OpenCV 4：只链实际调用的 core / imgproc / imgcodecs。
# imgcodecs 仍带它自己的 libjpeg-turbo（软件 JPEG），不改硬件编码。
set(OpenCV_DIR ${LIB_DIR}/cmake/opencv4)
find_package(OpenCV REQUIRED COMPONENTS core imgproc imgcodecs)
#Thread
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

add_subdirectory(rknn_crypto)

set(SRC_DIR "${PROJECT_SRC_DIR}/src")
# file(GLOB SRC_FILES "${SRC_DIR}/*.cc")

set(
    SRC_FILES
    ${SRC_DIR}/main.cc
    ${SRC_DIR}/BytekalmanFilter.cc
    ${SRC_DIR}/BYTETracker.cc
    ${SRC_DIR}/utils.cc
    ${SRC_DIR}/yolov5.cc
    ${SRC_DIR}/postprocess.cc
    ${SRC_DIR}/lapjv.cc
    ${SRC_DIR}/luckfox_mpi.cc
    ${SRC_DIR}/uuid4.cc
    ${SRC_DIR}/STrack.cc

    ${SRC_DIR}/mqtt.cpp
    ${SRC_DIR}/occlusion.cpp
    ${SRC_DIR}/ac658_frame.cpp
    ${SRC_DIR}/ac658_spi.cpp
    ${SRC_DIR}/ac658_link.cpp
    ${SRC_DIR}/ac658_v2.cpp
    ${SRC_DIR}/ac658_v2_link.cpp
    ${SRC_DIR}/ac658_at.cpp
    ${SRC_DIR}/ac658_mqtt.cpp
    ${SRC_DIR}/ac658_http.cpp
    ${SRC_DIR}/ac658_dual.cpp
    ${SRC_DIR}/udp.cpp
    ${SRC_DIR}/chrono_fix.cpp

    ${SRC_DIR}/image_encoder.cc

    ${SRC_DIR}/../wifi/atbm.c
    # ${SRC_DIR}/../hexproto/atbm.c
)
if(RV1106_ENABLE_RTMP)
    list(APPEND SRC_FILES ${SRC_DIR}/rtmp.cpp)
endif()
if(RV1106_ENABLE_NETSCAN)
    list(APPEND SRC_FILES ${SRC_DIR}/network_scanner.cpp)
endif()

add_executable(${PROJECT_NAME} ${SRC_FILES})
target_compile_definitions(${PROJECT_NAME} PRIVATE
    RV1106_ENABLE_RTMP=$<BOOL:${RV1106_ENABLE_RTMP}>
    RV1106_ENABLE_NETSCAN=$<BOOL:${RV1106_ENABLE_NETSCAN}>
)

set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wno-attributes -Wno-write-strings")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wno-psabi")
add_compile_options(
    # -g 
    -g0
    -ffunction-sections -fdata-sections
    -Os
    -s
    -Wall
    -DISP_HW_V30 -DRKPLATFORM=ON -DARCH64=OFF
    -DROCKIVA -DUAPI2
    -D_LARGEFILE_SOURCE -D_LARGEFILE64_SOURCE -D_FILE_OFFSET_BITS=64 
)
target_link_options(${PROJECT_NAME} PRIVATE
    -ffunction-sections -fdata-sections
    -Wl,--gc-sections
    -flto -s
)

set(CMAKE_EXE_LINKER_FLAGS  "${CMAKE_EXE_LINKER_FLAGS} -Wl,-rpath-link,${CMAKE_CURRENT_SOURCE_DIR}/lib:/usr/lib:${RV1106_BOARD_LIB}")

target_link_libraries(
    ${PROJECT_NAME}  
    ${OpenCV_LIBS}

    atomic
    Threads::Threads
    rknnmrt
    rockiva
    sample_comm
    rockit
    rockchip_mpp
    rkaiq
    rtsp
    pthread
    ${MOSQUITTO_LIB}
    ${SSL_LIB}
    ${CRYPTO_LIB}
    ${HV_LIB}
    ${SERIAL_LIB}
    rknn_crypto
)
if(RV1106_ENABLE_RTMP)
    target_link_libraries(${PROJECT_NAME} ${RTMP_LIB})
endif()

get_target_property(LINKED_LIBS ${PROJECT_NAME} LINK_LIBRARIES) 
message(STATUS "Linked libraries: ${LINKED_LIBS}")
target_include_directories(${PROJECT_NAME} PRIVATE                        
                            ${OpenCV_INCLUDE_DIRS}
                            ${PROJECT_SRC_DIR}/include
                            ${CMAKE_CURRENT_SOURCE_DIR}
                            ${CMAKE_CURRENT_SOURCE_DIR}/utils
                            ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/rknpu2/include
                            ${CMAKE_CURRENT_SOURCE_DIR}/common 
                            ${CMAKE_CURRENT_SOURCE_DIR}/common/isp3.x   
                            ${CMAKE_CURRENT_SOURCE_DIR}/include
                            ${CMAKE_CURRENT_SOURCE_DIR}/include/rknn
                            ${CMAKE_CURRENT_SOURCE_DIR}/include/rkaiq
                            ${CMAKE_CURRENT_SOURCE_DIR}/include/rkaiq/uAPI2
                            ${CMAKE_CURRENT_SOURCE_DIR}/include/rkaiq/common
                            ${CMAKE_CURRENT_SOURCE_DIR}/include/rkaiq/xcore
                            ${CMAKE_CURRENT_SOURCE_DIR}/include/rkaiq/algos
                            ${CMAKE_CURRENT_SOURCE_DIR}/include/rkaiq/iq_parser
                            ${CMAKE_CURRENT_SOURCE_DIR}/include/rkaiq/iq_parser_v2
                            ${CMAKE_CURRENT_SOURCE_DIR}/include/rkaiq/smartIr
                            
                            ${MOSQUITTO_INCLUDE_DIR}
                            ${HV_INCLUDE_DIR}
                            ${SERIAL_INCLUDE_DIR}
                            
                            ${SRC_DIR}
                            
                            ${CMAKE_SOURCE_DIR}/rknn_crypto
                          )
if(RV1106_ENABLE_RTMP)
    target_include_directories(${PROJECT_NAME} PRIVATE ${RTMP_INCLUDE_DIR})
endif()
                          

set(CMAKE_INSTALL_PREFIX ${CMAKE_CURRENT_SOURCE_DIR}/install)

SET(MODEL_DIR "${PROJECT_SRC_DIR}/model")
file(GLOB MODEL_FILES "${MODEL_DIR}/*")  
install(FILES ${MODEL_FILES} DESTINATION ${CMAKE_INSTALL_PREFIX}/model)                    

install(TARGETS ${PROJECT_NAME} DESTINATION ${CMAKE_INSTALL_PREFIX})

add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
    # COMMAND /mnt/d/test/scrcpy-win64/adb.exe push ${CMAKE_INSTALL_PREFIX}/. /dev/demo
    # COMMAND /mnt/d/test/scrcpy-win64/adb.exe push ${CMAKE_BINARY_DIR}/${PROJECT_NAME} /userdata
    # COMMAND /mnt/d/test/scrcpy-win64/adb.exe shell chmod +x /userdata/${PROJECT_NAME}
    COMMAND adb -s 7e75af16f36c01db push ${CMAKE_BINARY_DIR}/${PROJECT_NAME} /userdata
    COMMAND adb -s 7e75af16f36c01db shell chmod +x /userdata/${PROJECT_NAME}
)
