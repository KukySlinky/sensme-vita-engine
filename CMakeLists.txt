cmake_minimum_required(VERSION 3.13)
project(SensMeVitaEngine C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

set(VITA_APP_NAME "SensMeVitaEngine")
set(VITA_TITLEID  "SMVE00001")
set(VITA_VERSION  "01.00")

add_executable(${PROJECT_NAME}
    source/main.c
)

target_link_libraries(${PROJECT_NAME}
    vita2d
    SceAppMgr_stub
    SceAppUtil_stub
    SceCommonDialog_stub
    SceDisplay_stub
    SceGxm_stub
    SceCtrl_stub
    SceTouch_stub
    SceMotion_stub
    SceKernelThreadMgr_stub
    SceRtc_stub
    SceLibKernel_stub
    jpeg
    png
    z
    m
)

vita_create_self(${PROJECT_NAME}.self ${PROJECT_NAME})

vita_create_vpk(${PROJECT_NAME}.vpk ${VITA_TITLEID} ${PROJECT_NAME}.self
    VERSION ${VITA_VERSION}
    NAME ${VITA_APP_NAME}
)
