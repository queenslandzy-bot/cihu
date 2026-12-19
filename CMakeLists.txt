cmake_minimum_required(VERSION 3.14)
project(png3d_editor C)
set(CMAKE_C_STANDARD 99)

include(FetchContent)

# --- raylib (diunduh otomatis dari GitHub) ---
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
FetchContent_Declare(raylib
    GIT_REPOSITORY https://github.com/raysan5/raylib.git
    GIT_TAG 5.5
    GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(raylib)

# --- raygui (satu file header, diunduh otomatis) ---
set(RAYGUI_DIR ${CMAKE_BINARY_DIR}/raygui)
if(NOT EXISTS ${RAYGUI_DIR}/raygui.h)
    file(DOWNLOAD
        https://raw.githubusercontent.com/raysan5/raygui/4.0/src/raygui.h
        ${RAYGUI_DIR}/raygui.h
        STATUS dl_status)
    list(GET dl_status 0 dl_code)
    if(NOT dl_code EQUAL 0)
        message(FATAL_ERROR "Gagal unduh raygui.h: ${dl_status}")
    endif()
endif()

# --- Lua 5.4: bahasa skrip untuk logika game ---
FetchContent_Declare(lua URL https://www.lua.org/ftp/lua-5.4.7.tar.gz)
FetchContent_MakeAvailable(lua)
set(LUA_SRC_DIR ${lua_SOURCE_DIR}/src)
set(LUA_FILES
    lapi.c lcode.c lctype.c ldebug.c ldo.c ldump.c lfunc.c lgc.c llex.c lmem.c lobject.c
    lopcodes.c lparser.c lstate.c lstring.c ltable.c ltm.c lundump.c lvm.c lzio.c
    lauxlib.c lbaselib.c lcorolib.c ldblib.c liolib.c lmathlib.c loadlib.c loslib.c
    lstrlib.c ltablib.c lutf8lib.c linit.c)
list(TRANSFORM LUA_FILES PREPEND ${LUA_SRC_DIR}/)
add_library(lualib54 STATIC ${LUA_FILES})
target_include_directories(lualib54 PUBLIC ${LUA_SRC_DIR})
if(UNIX AND NOT EMSCRIPTEN)
    target_link_libraries(lualib54 PUBLIC m)
endif()

if(EMSCRIPTEN)
    set(CMAKE_EXECUTABLE_SUFFIX ".html")
endif()

add_executable(engine src/main.c)
target_include_directories(engine PRIVATE ${RAYGUI_DIR})
target_link_libraries(engine raylib lualib54)

if(EMSCRIPTEN)
    set_target_properties(engine PROPERTIES OUTPUT_NAME "index")
    target_link_options(engine PRIVATE
        -sUSE_GLFW=3
        -sALLOW_MEMORY_GROWTH=1
        "-sEXPORTED_FUNCTIONS=_main,_malloc,_free,_OnAtlasBytes,_OnScriptText"
        "-sEXPORTED_RUNTIME_METHODS=UTF8ToString,stringToUTF8,lengthBytesUTF8,HEAPU8"
        "SHELL:--shell-file ${CMAKE_SOURCE_DIR}/shell.html")
    file(GLOB ASSET_FILES "${CMAKE_SOURCE_DIR}/assets/*")
    if(ASSET_FILES)
        target_link_options(engine PRIVATE
            "SHELL:--preload-file ${CMAKE_SOURCE_DIR}/assets@/assets")
    endif()
elseif(EXISTS ${CMAKE_SOURCE_DIR}/assets)
    add_custom_command(TARGET engine POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                ${CMAKE_SOURCE_DIR}/assets $<TARGET_FILE_DIR:engine>/assets)
endif()
