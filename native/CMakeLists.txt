# Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
# Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
cmake_minimum_required(VERSION 3.16)
project(rns510core C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
# the C runtime linked in, so the programs run without the Visual C++ redistributable
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

add_library(rns510core SHARED src/rns510core.cpp src/rns510db.cpp src/rns510route.cpp src/rns510inflate.cpp src/rns510tiles.cpp
  third_party/sqlite/sqlite3.c
  third_party/zlib/adler32.c third_party/zlib/crc32.c third_party/zlib/inffast.c
  third_party/zlib/inflate.c third_party/zlib/inftrees.c third_party/zlib/zutil.c)
# firmware menu drawing
target_sources(rns510core PRIVATE src/rns510render.cpp)
set_source_files_properties(third_party/sqlite/sqlite3.c PROPERTIES COMPILE_DEFINITIONS
  "SQLITE_THREADSAFE=1;SQLITE_DEFAULT_MEMSTATUS=0;SQLITE_OMIT_LOAD_EXTENSION;SQLITE_OMIT_DEPRECATED;SQLITE_DQS=0")
# area road naming and map drawing loops
target_sources(rns510core PRIVATE src/rns510draw.cpp)
# POI coordinates, house numbers and street names loaded after the disc opens
target_sources(rns510core PRIVATE src/rns510loads.cpp)
# drawing tiles
target_sources(rns510core PRIVATE src/rns510tiles_draw.cpp)
target_include_directories(rns510core PRIVATE src third_party/sqlite third_party/zlib)
target_compile_definitions(rns510core PRIVATE RNS510CORE_BUILD)
if(MSVC)
  target_compile_options(rns510core PRIVATE /O2 /utf-8 $<$<COMPILE_LANGUAGE:CXX>:/W3 /EHsc>)
  set_source_files_properties(third_party/sqlite/sqlite3.c third_party/zlib/adler32.c third_party/zlib/crc32.c
    third_party/zlib/inffast.c third_party/zlib/inflate.c third_party/zlib/inftrees.c third_party/zlib/zutil.c
    PROPERTIES COMPILE_OPTIONS "/W0")
else()
  target_compile_options(rns510core PRIVATE -O2 -Wall)
  set_target_properties(rns510core PROPERTIES PREFIX "lib")
endif()

# stand-in for the navigation engine (navcore) the firmware's Java HMI talks to over TCP
add_executable(navserver src/navserver/navserver.cpp src/navserver/proto.cpp src/navserver/disc.cpp
  src/navserver/address.cpp src/navserver/route.cpp src/navserver/mapview.cpp src/navserver/fea.cpp src/navserver/poi.cpp src/navserver/edb.cpp
  src/navserver/disccheck.cpp src/navserver/conform.cpp)
target_include_directories(navserver PRIVATE src)
target_link_libraries(navserver PRIVATE rns510core)
if(MSVC)
  target_compile_options(navserver PRIVATE /O2 /utf-8 /W3 /EHsc)
endif()
if(WIN32)
  target_link_libraries(navserver PRIVATE ws2_32 d2d1 dwrite windowscodecs ole32)
endif()

# the unit's file players (MP3/WMA from the SD card, the disc, the hard disk) on Media Foundation;
# its DVD player on the user's libVLC, loaded at run time; the voice output on Windows' speech
if(WIN32)
  add_executable(mediaserver src/mediaserver/mediaserver.cpp src/mediaserver/dvd.cpp src/mediaserver/voice.cpp src/mediaserver/beep.cpp src/mediaserver/radio.cpp)
  target_link_libraries(mediaserver PRIVATE ws2_32 mfplat mfplay mfuuid ole32 oleaut32 sapi winmm user32 gdi32 advapi32)
  if(MSVC)
    target_compile_options(mediaserver PRIVATE /O2 /utf-8 /W3 /EHsc)
  endif()
endif()

# the car's phone box on the PC's Bluetooth: the hands-free and phonebook profiles to the user's phone
if(WIN32)
  add_executable(phoneserver src/phoneserver/phoneserver.cpp)
  target_link_libraries(phoneserver PRIVATE ws2_32 bthprops)
  if(MSVC)
    target_compile_options(phoneserver PRIVATE /O2 /utf-8 /W3 /EHsc)
  endif()
endif()

# the launcher (rns510host.exe): firmware disc + map disc -> sandbox, navserver, the firmware
if(WIN32)
  add_executable(rns510host WIN32 src/launcher/launcher.cpp src/launcher/frg.cpp src/navserver/disc.cpp
    src/navserver/disccheck.cpp
    third_party/zlib/adler32.c third_party/zlib/crc32.c third_party/zlib/inffast.c
    third_party/zlib/inflate.c third_party/zlib/inftrees.c third_party/zlib/zutil.c)
  target_include_directories(rns510host PRIVATE src third_party/zlib)
  target_link_libraries(rns510host PRIVATE comdlg32 shell32 ole32)
  if(MSVC)
    target_compile_options(rns510host PRIVATE /O2 /utf-8 $<$<COMPILE_LANGUAGE:CXX>:/W3 /EHsc>)
  endif()
endif()
