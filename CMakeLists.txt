cmake_minimum_required(VERSION 3.16)
project(xesession
    VERSION 0.1.0
    DESCRIPTION "SQL Server Extended Events session driver + ring-buffer parser"
    LANGUAGES CXX
)

option(XESESSION_BUILD_TESTS "Build libxesession tests" ON)
option(XESESSION_INSTALL     "Install libxesession targets" ON)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

add_library(xesession STATIC
    src/xesession.cpp
)
add_library(xesession::xesession ALIAS xesession)

target_include_directories(xesession
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_compile_features(xesession PUBLIC cxx_std_17)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(xesession PRIVATE
        -Wall -Wextra -Wno-unused-parameter
    )
endif()

if(XESESSION_BUILD_TESTS)
    enable_testing()
    add_executable(xesession_test_parser tests/test_xesession.cpp)
    target_link_libraries(xesession_test_parser PRIVATE xesession)
    add_test(NAME xesession_parser COMMAND xesession_test_parser)
endif()

if(XESESSION_INSTALL)
    include(GNUInstallDirs)
    include(CMakePackageConfigHelpers)

    install(TARGETS xesession
        EXPORT xesessionTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    )
    install(DIRECTORY include/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    )
    install(EXPORT xesessionTargets
        FILE xesessionTargets.cmake
        NAMESPACE xesession::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/xesession
    )
endif()
