cmake_minimum_required(VERSION 3.13)
project(SensMeVitaEngine C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

add_executable(${PROJECT_NAME}
    source/main.c
)

target_link_libraries(${PROJECT_NAME}
    vita2d
    SceDisplay_stub
    SceGxm_stub
    SceCtrl_stub
    SceKernelThreadMgr_stub
    SceLibKernel_stub
    m
)

vita_create_self(${PROJECT_NAME}.self ${PROJECT_NAME})

vita_create_param_sfo(PARAM.SFO "${PROJECT_NAME}"
    VERSION "01.00"
)

vita_create_vpk(${PROJECT_NAME}.vpk ${PROJECT_NAME}.self
    PARAM.SFO
    FILES
)
cmake_minimum_required(VERSION 3.13)
project(SensMeVitaEngine C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

add_executable(${PROJECT_NAME}
    source/main.c
)

target_link_libraries(${PROJECT_NAME}
    vita2d
    SceDisplay_stub
    SceGxm_stub
    SceCtrl_stub
    SceKernelThreadMgr_stub
    SceLibKernel_stub
    m
)

vita_create_self(${PROJECT_NAME}.self ${PROJECT_NAME})

vita_create_param_sfo(PARAM.SFO "${PROJECT_NAME}"
    VERSION "01.00"
)

vita_create_vpk(${PROJECT_NAME}.vpk ${PROJECT_NAME}.self
    PARAM.SFO
    FILES
)
