cmake_minimum_required(VERSION 3.21)
project(MatrixRouter VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)

if(MSVC)
  add_compile_options(/W3 /utf-8 /EHsc /permissive- /bigobj)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

find_package(Drogon CONFIG REQUIRED)
find_package(boost_beast CONFIG REQUIRED)
find_package(boost_asio CONFIG REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(ZLIB REQUIRED)
find_package(CURL CONFIG REQUIRED)
find_package(jsoncpp CONFIG REQUIRED)
find_package(unofficial-sqlite3 CONFIG REQUIRED)
find_package(Python3 COMPONENTS Interpreter REQUIRED)

# Reuse an available compiler cache when one is installed. This keeps the
# Ninja build incremental and makes clean rebuilds cache-friendly without
# changing the toolchain. `-DMR_CCACHE=OFF` opts out.
option(MR_CCACHE "Use ccache or sccache when available" ON)
if(MR_CCACHE)
  find_program(MR_CCACHE_PROGRAM ccache)
  if(NOT MR_CCACHE_PROGRAM)
    find_program(MR_CCACHE_PROGRAM sccache)
  endif()
  if(MR_CCACHE_PROGRAM)
    set(CMAKE_C_COMPILER_LAUNCHER "${MR_CCACHE_PROGRAM}")
    set(CMAKE_CXX_COMPILER_LAUNCHER "${MR_CCACHE_PROGRAM}")
  endif()
endif()

# QuickJS (quickjs-ng) embedded as a static library. Prefer the vendored
# submodule/checkout under third_party/quickjs-ng; fall back to FetchContent
# when it is missing (network access or a populated source dir required).
set(QJS_SOURCE_DIR "${CMAKE_SOURCE_DIR}/third_party/quickjs-ng")
if(NOT EXISTS "${QJS_SOURCE_DIR}/quickjs.c")
  include(FetchContent)
  FetchContent_Declare(quickjs_ng
    GIT_REPOSITORY https://github.com/quickjs-ng/quickjs.git
    GIT_TAG v0.18.0
    GIT_SHALLOW TRUE
  )
  FetchContent_GetProperties(quickjs_ng)
  if(NOT quickjs_ng_POPULATED)
    FetchContent_Populate(quickjs_ng)
  endif()
  set(QJS_SOURCE_DIR "${quickjs_ng_SOURCE_DIR}")
endif()
set(QJS_BUILD_LIBC OFF CACHE BOOL "" FORCE)
set(QJS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(QJS_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
add_subdirectory("${QJS_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/quickjs-ng" EXCLUDE_FROM_ALL)

option(MR_EMBED_FRONTEND "Embed the built frontend into the gateway" ON)
option(MR_INCREMENTAL_LINK "Enable MSVC incremental linking" OFF)
if(MSVC AND MR_INCREMENTAL_LINK)
  add_link_options(/DEBUG /INCREMENTAL /OPT:NOREF /OPT:NOICF)
endif()

set(FRONTEND_DIST "${CMAKE_SOURCE_DIR}/frontend/dist")
if(MR_EMBED_FRONTEND AND NOT EXISTS "${FRONTEND_DIST}/index.html")
  message(FATAL_ERROR "MR_EMBED_FRONTEND=ON requires frontend/dist/index.html. Build the frontend first.")
endif()
set(GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
set(GENERATED_MIGRATIONS "${GENERATED_DIR}/migrations_embedded.cpp")
file(MAKE_DIRECTORY "${GENERATED_DIR}")
file(GLOB MIGRATION_FILES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/migrations/*.sql")

set(EMBEDDED_ASSET_SOURCES "")
if(MR_EMBED_FRONTEND)
  set(GENERATED_FRONTEND "${GENERATED_DIR}/frontend_embedded.cpp")
  file(GLOB_RECURSE FRONTEND_ASSET_FILES CONFIGURE_DEPENDS "${FRONTEND_DIST}/*")

  add_custom_command(
    OUTPUT "${GENERATED_FRONTEND}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/gen_frontend.py"
            "${FRONTEND_DIST}" "${GENERATED_FRONTEND}"
    DEPENDS
      "${CMAKE_SOURCE_DIR}/scripts/gen_frontend.py"
      ${FRONTEND_ASSET_FILES}
    COMMENT "Generating embedded frontend assets"
  )
  list(APPEND EMBEDDED_ASSET_SOURCES "${GENERATED_FRONTEND}")
endif()

add_custom_command(
  OUTPUT "${GENERATED_MIGRATIONS}"
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/gen_migrations.py"
          "${CMAKE_SOURCE_DIR}/migrations" "${GENERATED_MIGRATIONS}"
  DEPENDS
    "${CMAKE_SOURCE_DIR}/scripts/gen_migrations.py"
    ${MIGRATION_FILES}
  COMMENT "Generating embedded migrations"
)

if(MR_EMBED_FRONTEND)
  add_custom_target(generated_assets
    DEPENDS "${GENERATED_FRONTEND}" "${GENERATED_MIGRATIONS}"
  )
endif()

file(GLOB_RECURSE BACKEND_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/backend/src/*.cpp")
list(FILTER BACKEND_SOURCES EXCLUDE REGEX "/backend/src/main\\.cpp$")

add_library(matrixrouter_core OBJECT
  ${BACKEND_SOURCES}
  ${EMBEDDED_ASSET_SOURCES}
  ${GENERATED_MIGRATIONS}
)
if(MR_EMBED_FRONTEND)
  add_dependencies(matrixrouter_core generated_assets)
endif()

target_include_directories(matrixrouter_core PUBLIC
  "${CMAKE_SOURCE_DIR}/backend/include"
  "${CMAKE_SOURCE_DIR}/backend/src"
  "${CMAKE_SOURCE_DIR}/plugin-sdk/include"
  "${GENERATED_DIR}"
)

target_link_libraries(matrixrouter_core PUBLIC
  qjs
  Drogon::Drogon
  Boost::beast
  Boost::asio
  OpenSSL::SSL
  OpenSSL::Crypto
  ZLIB::ZLIB
  CURL::libcurl
  JsonCpp::JsonCpp
  unofficial::sqlite3::sqlite3
)

add_executable(matrixrouter
  "${CMAKE_SOURCE_DIR}/backend/src/main.cpp"
)
target_link_libraries(matrixrouter PRIVATE matrixrouter_core)

if(MR_EMBED_FRONTEND)
  target_compile_definitions(matrixrouter_core PRIVATE MR_EMBED_FRONTEND=1)
endif()

if(MSVC)
  target_compile_options(matrixrouter_core PRIVATE /W3)
  target_compile_options(matrixrouter PRIVATE /W3)
else()
  target_compile_options(matrixrouter_core PRIVATE -Wall -Wextra)
  target_compile_options(matrixrouter PRIVATE -Wall -Wextra)
endif()

# Copy runtime DLLs next to the executable on Windows (including transitive
# dependencies such as OpenSSL and zlib that are not direct link targets).
if(WIN32)
  add_custom_command(TARGET matrixrouter POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_RUNTIME_DLLS:matrixrouter>
            $<TARGET_FILE_DIR:matrixrouter>
    COMMAND_EXPAND_LISTS
  )
  set(VCPKG_EXTRA_DLLS "")
  foreach(prefix IN LISTS CMAKE_PREFIX_PATH)
    file(GLOB _prefix_dlls "${prefix}/bin/*.dll")
    list(APPEND VCPKG_EXTRA_DLLS ${_prefix_dlls})
  endforeach()
  if(VCPKG_EXTRA_DLLS)
    add_custom_command(TARGET matrixrouter POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
              ${VCPKG_EXTRA_DLLS}
              $<TARGET_FILE_DIR:matrixrouter>
    )
  endif()
endif()

# ---------------------------------------------------------------------------
# Plugin SDK examples and ABI compile test
# ---------------------------------------------------------------------------
if(NOT EXISTS "${CMAKE_SOURCE_DIR}/plugin-sdk/include/mr/gw_plugin.h" OR
   NOT EXISTS "${CMAKE_SOURCE_DIR}/plugin-sdk/include/mr/gw_plugin_ext.h" OR
   NOT EXISTS "${CMAKE_SOURCE_DIR}/plugin-sdk/tests/abi_header_test.c")
  message(FATAL_ERROR "Plugin SDK headers and ABI test sources are required")
endif()
if(EXISTS "${CMAKE_SOURCE_DIR}/plugin-sdk/include/mr/gw_plugin.h")
  add_library(gw_example_c SHARED
    "${CMAKE_SOURCE_DIR}/plugin-sdk/examples/c_plugin/gw_example_c.c")
  target_include_directories(gw_example_c PRIVATE "${CMAKE_SOURCE_DIR}/plugin-sdk/include")

  add_library(gw_example_cpp SHARED
    "${CMAKE_SOURCE_DIR}/plugin-sdk/examples/cpp_plugin/gw_example_cpp.cpp")
  target_include_directories(gw_example_cpp PRIVATE "${CMAKE_SOURCE_DIR}/plugin-sdk/include")
  target_compile_features(gw_example_cpp PRIVATE cxx_std_17)

  enable_testing()

  # ABI compatibility check builds and runs the header test as C (not C++).
  add_executable(abi_header_test
    "${CMAKE_SOURCE_DIR}/plugin-sdk/tests/abi_header_test.c")
  target_include_directories(abi_header_test PRIVATE "${CMAKE_SOURCE_DIR}/plugin-sdk/include")
  add_test(NAME abi_header COMMAND abi_header_test)

  add_library(gw_test_bad_header SHARED
    "${CMAKE_SOURCE_DIR}/plugin-sdk/tests/gw_test_bad_header.c")
  target_include_directories(gw_test_bad_header PRIVATE "${CMAKE_SOURCE_DIR}/plugin-sdk/include")

  add_executable(backend_tests
    "${CMAKE_SOURCE_DIR}/backend/tests/core_tests.cpp")
  target_compile_definitions(backend_tests PRIVATE
    MR_CHECKIN_PLUGIN_DIR="${CMAKE_SOURCE_DIR}/plugins/examples/checkin-demo"
  )
  target_link_libraries(backend_tests PRIVATE matrixrouter_core)
  target_compile_definitions(backend_tests PRIVATE
    MR_PLUGIN_C_PATH="$<TARGET_FILE:gw_example_c>"
    MR_PLUGIN_CPP_PATH="$<TARGET_FILE:gw_example_cpp>"
    MR_PLUGIN_BAD_HEADER_PATH="$<TARGET_FILE:gw_test_bad_header>"
  )
  add_dependencies(backend_tests gw_example_c gw_example_cpp gw_test_bad_header abi_header_test)
  add_test(NAME backend_core COMMAND backend_tests)
endif()
