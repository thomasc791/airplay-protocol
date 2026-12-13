cmake_minimum_required(VERSION 3.16)
project(AirPlayReceiver CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE MinSizeRel)
endif()

option(AIRPLAY_WIFI_SETUP "Wi-Fi onboarding through a setup access point (NetworkManager)" ON)

add_compile_options(-Wall -Wextra -Wshadow -fno-rtti -ffunction-sections -fdata-sections)

include(CheckIPOSupported)
check_ipo_supported(RESULT LTO_SUPPORTED)
if(LTO_SUPPORTED)
  set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_MINSIZEREL ON)
  set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
endif()

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)
pkg_check_modules(DEPS REQUIRED IMPORTED_TARGET avahi-client libavcodec libavutil alsa)

add_subdirectory(lib/bytes)
add_subdirectory(lib/plist)
add_subdirectory(lib/tlv8)

set(SOURCES
  src/audio.cpp src/crypto.cpp src/fairplay.cpp src/main.cpp src/pairing.cpp src/ptp.cpp src/server.cpp
  src/session.cpp src/settings.cpp src/srp.cpp src/stream.cpp src/util.cpp
  src/hal/mdns.cpp src/hal/net.cpp src/network/portal.cpp)
if(AIRPLAY_WIFI_SETUP)
  pkg_check_modules(NM REQUIRED IMPORTED_TARGET libnm)
  list(APPEND SOURCES src/network/wifi.cpp)
endif()

file(READ web/index.html WEB_PAGE)
configure_file(web/web_page.hpp.in generated/web_page.hpp @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS web/index.html)

add_executable(${PROJECT_NAME} ${SOURCES})
target_include_directories(${PROJECT_NAME} PRIVATE include ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_link_options(${PROJECT_NAME} PRIVATE -Wl,--gc-sections -Wl,--as-needed $<$<CONFIG:MinSizeRel,Release>:-s>)
target_link_libraries(${PROJECT_NAME} PRIVATE plist tlv8 Threads::Threads OpenSSL::Crypto PkgConfig::DEPS)
if(AIRPLAY_WIFI_SETUP)
  target_compile_definitions(${PROJECT_NAME} PRIVATE AIRPLAY_WIFI_SETUP)
  target_link_libraries(${PROJECT_NAME} PRIVATE PkgConfig::NM)
endif()

install(TARGETS ${PROJECT_NAME})
