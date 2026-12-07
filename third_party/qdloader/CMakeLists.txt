cmake_minimum_required(VERSION 3.13)
project(linkg_qdloader LANGUAGES C)

add_executable(qdloader
    main.c
    upgrade.c
    usbfs/usbfs.c
    FBFDownloader/asr1.c
    FBFDownloader/WtptpDownloader.c
)

set_target_properties(qdloader PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
target_compile_definitions(qdloader PRIVATE _DEFAULT_SOURCE)
target_compile_options(qdloader PRIVATE -Wall -Wextra -Werror -Os -ffunction-sections -fdata-sections)
target_link_options(qdloader PRIVATE -Wl,--gc-sections -s)

if(NOT CMAKE_CROSSCOMPILING)
    include(CTest)
    if(BUILD_TESTING)
        add_subdirectory(tests)
    endif()
endif()
