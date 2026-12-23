cmake_minimum_required(VERSION 3.21)
project(Folix VERSION 1.5.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

if(APPLE)
    enable_language(OBJCXX)   # Packix's macOS layer is Objective-C++
endif()

find_package(Qt6 REQUIRED COMPONENTS Widgets Concurrent Network Multimedia MultimediaWidgets)
find_package(CURL REQUIRED)

include(cmake/packix.cmake)

# App icon from logo.png (transparent corners, every size)
add_executable(makeicon tools/makeicon.cpp)
target_link_libraries(makeicon PRIVATE Qt6::Gui)

set(FOLIX_SOURCES
    src/main.cpp
    src/Backend.cpp src/Backend.h
    src/Tools.cpp src/Tools.h
    src/Platform.cpp src/Platform.h
    src/LocalBackend.cpp src/LocalBackend.h
    src/AdbBackend.cpp src/AdbBackend.h
    src/FtpBackend.cpp src/FtpBackend.h
    src/Devices.cpp src/Devices.h
    src/FileTypes.cpp src/FileTypes.h
    src/FileModel.cpp src/FileModel.h
    src/Protection.cpp src/Protection.h
    src/Dialogs.cpp src/Dialogs.h
    src/JobDialog.cpp src/JobDialog.h
    src/Operations.cpp src/Operations.h
    src/Preview.cpp src/Preview.h
    src/Viewer.cpp src/Viewer.h
    src/ConnectionDialog.cpp src/ConnectionDialog.h
    src/FilePanel.cpp src/RowDelegate.cpp src/FilePanel.h
    src/MainWindow.cpp src/MainWindow.h
    src/SecureStore.h
    src/SizeIndex.cpp src/SizeIndex.h
    src/InfoDialog.cpp src/InfoDialog.h
    src/AutoOpen.cpp src/AutoOpen.h
    src/FullDiskAccess.cpp src/FullDiskAccess.h
    src/Log.cpp src/Log.h
    src/LogViewer.cpp src/LogViewer.h
    src/Archives.cpp src/Archives.h
    src/Donate.cpp src/Donate.h
    src/SpaceAnalyzer.cpp src/SpaceAnalyzer.h
    src/DiskHealth.cpp src/DiskHealth.h src/DiskHealthReader.cpp src/DiskHealthReader.h
    src/Trash.cpp src/Trash.h
    src/TrashWindow.cpp src/TrashWindow.h
    src/ArchiveBackend.cpp src/ArchiveBackend.h
    src/Shred.cpp src/Shred.h
    src/ShredDialog.cpp src/ShredDialog.h
    src/Recovery.cpp src/Recovery.h
    resources/folix.qrc
)

if(APPLE)
    set(FOLIX_ICNS ${CMAKE_CURRENT_BINARY_DIR}/Folix.icns)
    add_custom_command(
        OUTPUT ${FOLIX_ICNS}
        COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tools/make_icns.sh $<TARGET_FILE:makeicon>
                ${CMAKE_CURRENT_SOURCE_DIR}/resources/logo.png ${FOLIX_ICNS}
        DEPENDS makeicon resources/logo.png tools/make_icns.sh
        COMMENT "Building Folix.icns")
    set_source_files_properties(${FOLIX_ICNS} PROPERTIES MACOSX_PACKAGE_LOCATION Resources GENERATED TRUE)

    add_executable(Folix MACOSX_BUNDLE ${FOLIX_SOURCES} src/SecureStore.cpp ${FOLIX_ICNS})
    target_link_libraries(Folix PRIVATE
        "-framework Security" "-framework CoreFoundation" "-framework CoreServices")
    target_link_libraries(Folix PRIVATE "-framework IOKit")   # disk wear (NVMe SMART)
    set_target_properties(Folix PROPERTIES
        MACOSX_BUNDLE_INFO_PLIST ${CMAKE_CURRENT_SOURCE_DIR}/resources/Info.plist.in
        MACOSX_BUNDLE_BUNDLE_NAME Folix
        MACOSX_BUNDLE_GUI_IDENTIFIER com.umid.folix
        MACOSX_BUNDLE_ICON_FILE Folix.icns
        MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION}
        MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION})

    # Background helper that opens newly connected drives in Folix (no Qt, stays tiny)
    add_executable(FolixAgent agent/FolixAgent.cpp)
    target_link_libraries(FolixAgent PRIVATE "-framework CoreFoundation" "-framework DiskArbitration")
    add_dependencies(Folix FolixAgent)
    add_custom_command(TARGET Folix POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:FolixAgent> $<TARGET_BUNDLE_CONTENT_DIR:Folix>/MacOS/FolixAgent)

    # "Недавно удалённые": reads the raw disk to find deleted files on FAT/exFAT (no Qt; runs as root when needed)
    add_executable(FolixRecover recover/FolixRecover.cpp)
    add_dependencies(Folix FolixRecover)
    add_custom_command(TARGET Folix POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:FolixRecover> $<TARGET_BUNDLE_CONTENT_DIR:Folix>/MacOS/FolixRecover)
elseif(WIN32)
    set(FOLIX_ICO ${CMAKE_CURRENT_BINARY_DIR}/folix.ico)
    add_custom_command(
        OUTPUT ${FOLIX_ICO}
        COMMAND $<TARGET_FILE:makeicon> ${CMAKE_CURRENT_SOURCE_DIR}/resources/logo.png
                ${CMAKE_CURRENT_BINARY_DIR}/folix-1024.png ${FOLIX_ICO}
        DEPENDS makeicon resources/logo.png
        COMMENT "Building folix.ico")
    configure_file(resources/folix.rc.in ${CMAKE_CURRENT_BINARY_DIR}/folix.rc @ONLY)
    set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/folix.rc PROPERTIES OBJECT_DEPENDS ${FOLIX_ICO})

    add_executable(Folix WIN32 ${FOLIX_SOURCES} src/SecureStore_win.cpp ${CMAKE_CURRENT_BINARY_DIR}/folix.rc)
    target_link_libraries(Folix PRIVATE crypt32 advapi32)   # advapi32: user SID for the Recycle Bin
else()
    message(FATAL_ERROR "Folix is built for macOS and Windows")
endif()

target_compile_definitions(Folix PRIVATE FOLIX_VERSION="${PROJECT_VERSION}")
target_link_libraries(Folix PRIVATE
    Qt6::Widgets Qt6::Concurrent Qt6::Network Qt6::Multimedia Qt6::MultimediaWidgets CURL::libcurl packix_ui)
folix_bundle_packix(Folix)

# Archive tests (not part of the app): cmake --build build --target tst_archive && build/tst_archive
add_executable(tst_archive EXCLUDE_FROM_ALL tests/tst_archive.cpp
    src/ArchiveBackend.cpp src/Archives.cpp src/Backend.cpp src/LocalBackend.cpp src/Trash.cpp src/Platform.cpp
    src/Operations.cpp src/JobDialog.cpp src/Tools.cpp src/Log.cpp)
target_include_directories(tst_archive PRIVATE src)
target_compile_definitions(tst_archive PRIVATE FOLIX_VERSION="${PROJECT_VERSION}")
target_link_libraries(tst_archive PRIVATE packix_ui Qt6::Network)

# Scan speed check (not part of the app): cmake --build build --target bench_scan && build/bench_scan /
add_executable(bench_scan EXCLUDE_FROM_ALL tests/bench_scan.cpp src/LocalBackend.cpp src/Trash.cpp src/Backend.cpp src/Platform.cpp)
target_include_directories(bench_scan PRIVATE src)
target_link_libraries(bench_scan PRIVATE Qt6::Core)
add_executable(tst_catchup EXCLUDE_FROM_ALL tests/tst_catchup.cpp src/SizeIndex.cpp src/SizeIndex.h tests/SecureStore_plain.cpp
    src/LocalBackend.cpp src/Trash.cpp src/Backend.cpp src/Platform.cpp src/Log.cpp)
target_include_directories(tst_catchup PRIVATE src)
target_link_libraries(tst_catchup PRIVATE Qt6::Core Qt6::Concurrent "-framework Security" "-framework CoreFoundation" "-framework CoreServices")

# Copy speed check (not part of the app): cmake --build build --target bench_copy && build/bench_copy <from> <to>
add_executable(bench_copy EXCLUDE_FROM_ALL tests/bench_copy.cpp
    src/ArchiveBackend.cpp src/Archives.cpp src/Backend.cpp src/LocalBackend.cpp src/Trash.cpp src/Platform.cpp
    src/Operations.cpp src/JobDialog.cpp src/Tools.cpp src/Log.cpp)
target_include_directories(bench_copy PRIVATE src)
target_compile_definitions(bench_copy PRIVATE FOLIX_VERSION="${PROJECT_VERSION}")
target_link_libraries(bench_copy PRIVATE packix_ui Qt6::Network)

# Interface speed check (not part of the app): cmake --build build --target bench_ui && build/bench_ui <big folder> <tree>
if(APPLE)
    set(BENCH_UI_SOURCES ${FOLIX_SOURCES})
    list(FILTER BENCH_UI_SOURCES EXCLUDE REGEX "main.cpp|folix.qrc")
    foreach(bench bench_ui bench_index tst_panel)
        add_executable(${bench} EXCLUDE_FROM_ALL tests/${bench}.cpp ${BENCH_UI_SOURCES} tests/SecureStore_plain.cpp resources/folix.qrc)
        target_include_directories(${bench} PRIVATE src)
        target_compile_definitions(${bench} PRIVATE FOLIX_VERSION="${PROJECT_VERSION}")
        target_link_libraries(${bench} PRIVATE Qt6::Widgets Qt6::Concurrent Qt6::Network Qt6::Multimedia Qt6::MultimediaWidgets
            CURL::libcurl packix_ui "-framework Security" "-framework CoreFoundation" "-framework CoreServices" "-framework IOKit")
    endforeach()
endif()

# Fast file system code against Qt's own (not part of the app): cmake --build build --target tst_fastfs && build/tst_fastfs
add_executable(tst_fastfs EXCLUDE_FROM_ALL tests/tst_fastfs.cpp
    src/ArchiveBackend.cpp src/Archives.cpp src/Backend.cpp src/LocalBackend.cpp src/Trash.cpp src/Platform.cpp
    src/Operations.cpp src/JobDialog.cpp src/Tools.cpp src/Log.cpp)
target_include_directories(tst_fastfs PRIVATE src)
target_compile_definitions(tst_fastfs PRIVATE FOLIX_VERSION="${PROJECT_VERSION}")
target_link_libraries(tst_fastfs PRIVATE packix_ui Qt6::Network)

# Disk wear readout (not part of the app): cmake --build build --target tst_diskhealth && build/tst_diskhealth
add_executable(tst_diskhealth EXCLUDE_FROM_ALL tests/tst_diskhealth.cpp src/DiskHealthReader.cpp)
target_include_directories(tst_diskhealth PRIVATE src)
target_link_libraries(tst_diskhealth PRIVATE Qt6::Core)
if(APPLE)
    target_link_libraries(tst_diskhealth PRIVATE "-framework IOKit" "-framework CoreFoundation")
endif()

# Deep cleaning check on a temp tree (not part of the app): cmake --build build --target tst_shred && build/tst_shred
add_executable(tst_shred EXCLUDE_FROM_ALL tests/tst_shred.cpp src/Shred.cpp src/Trash.cpp src/LocalBackend.cpp src/Backend.cpp
    src/Platform.cpp src/JobDialog.cpp src/Tools.cpp src/Log.cpp)
target_include_directories(tst_shred PRIVATE src)
target_link_libraries(tst_shred PRIVATE Qt6::Widgets Qt6::Concurrent)

# Trash tests (not part of the app): cmake --build build --target tst_trash && build/tst_trash [/Volumes/Test]
add_executable(tst_trash EXCLUDE_FROM_ALL tests/tst_trash.cpp src/Trash.cpp src/LocalBackend.cpp src/Backend.cpp src/Platform.cpp)
target_include_directories(tst_trash PRIVATE src)
target_link_libraries(tst_trash PRIVATE Qt6::Core)

# Recovery check on throwaway disk images (macOS, not part of the app): cmake --build build --target tst_recover
if(APPLE)
    add_custom_target(tst_recover
        COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/tests/recover_test.py $<TARGET_FILE:FolixRecover>
        DEPENDS FolixRecover USES_TERMINAL)
endif()
