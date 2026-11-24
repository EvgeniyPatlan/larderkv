file(GLOB LARDERKV_CORE_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/*/*.cc)
list(FILTER LARDERKV_CORE_SOURCES EXCLUDE REGEX "/src/app/")

# Redis 7.2.5 deps/fpconv (Boost Software License 1.0): the exact double formatting of Redis replies.
add_library(fpconv STATIC ${PROJECT_SOURCE_DIR}/third_party/fpconv/fpconv_dtoa.c)
target_include_directories(fpconv PUBLIC ${PROJECT_SOURCE_DIR}/third_party/fpconv)
set_target_properties(fpconv PROPERTIES POSITION_INDEPENDENT_CODE ON)

# Redis 7.2.16 deps/lua: PUC-Rio Lua 5.1.5 + Redis patches + cjson/cmsgpack/struct/bit (see NOTICE, M5b H1).
set(LARDERKV_LUA_DIR ${PROJECT_SOURCE_DIR}/third_party/lua)
set(LARDERKV_LUA_SOURCES
  lapi.c lcode.c ldebug.c ldo.c ldump.c lfunc.c lgc.c llex.c lmem.c lobject.c lopcodes.c
  lparser.c lstate.c lstring.c ltable.c ltm.c lundump.c lvm.c lzio.c
  lauxlib.c lbaselib.c ldblib.c lmathlib.c lstrlib.c ltablib.c
  lua_cjson.c strbuf.c fpconv.c lua_cmsgpack.c lua_struct.c lua_bit.c)
list(TRANSFORM LARDERKV_LUA_SOURCES PREPEND ${LARDERKV_LUA_DIR}/)
add_library(larderkv_lua STATIC ${LARDERKV_LUA_SOURCES})
# SYSTEM: our warnings, -Werror and clang-tidy never report on Lua's headers.
target_include_directories(larderkv_lua SYSTEM PUBLIC ${LARDERKV_LUA_DIR})
target_compile_definitions(larderkv_lua PUBLIC LUA_ANSI PRIVATE ENABLE_CJSON_GLOBAL)
set_target_properties(larderkv_lua PROPERTIES C_STANDARD 99 POSITION_INDEPENDENT_CODE ON)
target_link_libraries(larderkv_lua PUBLIC m)
if(LARDERKV_SANITIZE STREQUAL "address")
  # Lua 5.1 casts out-of-range doubles to int (ltable.c, lstrlib.c, lua_cmsgpack.c), as Redis does.
  target_compile_options(larderkv_lua PRIVATE -fno-sanitize=float-cast-overflow)
endif()

# Redis 7.2.16 src/sha1.c (public domain, Steve Reid).
add_library(larderkv_sha1 STATIC ${PROJECT_SOURCE_DIR}/third_party/sha1/sha1.c)
target_include_directories(larderkv_sha1 SYSTEM PUBLIC ${PROJECT_SOURCE_DIR}/third_party/sha1)
set_target_properties(larderkv_sha1 PROPERTIES C_STANDARD 99 POSITION_INDEPENDENT_CODE ON)

add_library(larderkv_core STATIC ${LARDERKV_CORE_SOURCES})
target_include_directories(larderkv_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(larderkv_core
  PUBLIC spdlog::spdlog asio Threads::Threads
  PRIVATE tidesdb fpconv larderkv_lua larderkv_sha1)
larderkv_defaults(larderkv_core)
target_compile_definitions(larderkv_core PRIVATE LARDERKV_ALLOCATOR_NAME="${LARDERKV_ALLOCATOR_NAME}")

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/app/main.cc)
  add_executable(larderkv-server app/main.cc)
  if(LARDERKV_ALLOCATOR STREQUAL "mimalloc")
    # Third-party object: our warning flags and -Werror stay off it.
    target_sources(larderkv-server PRIVATE $<TARGET_OBJECTS:mimalloc-obj>)
  endif()
  target_link_libraries(larderkv-server PRIVATE larderkv_core)
  larderkv_defaults(larderkv-server)
endif()
