cmake_minimum_required(VERSION 3.24)
project(CameraDirector VERSION 0.1.0 LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 23)

find_package(CommonLibSSE CONFIG REQUIRED)

add_commonlibsse_plugin(${PROJECT_NAME}
    AUTHOR "you"
    NAME "Camera Director"
    VERSION ${PROJECT_VERSION}
    SOURCES src/main.cpp)

# Library headers need this set-up header included first in every source file
target_precompile_headers(${PROJECT_NAME} PRIVATE src/PCH.h)

# SKSE Menu Framework developer files live in /extern
target_include_directories(${PROJECT_NAME} PRIVATE extern src)
file(GLOB MENU_LIBS "${CMAKE_SOURCE_DIR}/extern/*.lib")
if(MENU_LIBS)
    target_link_libraries(${PROJECT_NAME} PRIVATE ${MENU_LIBS})
endif()
