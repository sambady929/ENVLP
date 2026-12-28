cmake_minimum_required(VERSION 3.21)
project(ENVLP VERSION 0.2.0 LANGUAGES CXX)

# The install() destinations below are relative to the prefix; newer CMake
# normalises them and says so.
if(POLICY CMP0177)
  cmake_policy(SET CMP0177 NEW)
endif()

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
# A prefix with a locally built GMP/CLN/GiNaC. Linux distributions and
# Homebrew both ship GiNaC, but macOS has no packaged GiNaC: build it there
# with
#     bash tools/build_deps.sh --prefix ~/local/deps
# and point CMake at it with -DENVLP_DEPS_PREFIX=~/local/deps
set(ENVLP_DEPS_PREFIX "" CACHE PATH "Prefix with a locally built GMP/CLN/GiNaC")

if(WIN32)
  # RC is required: the GUI embeds a manifest (Common-Controls 6.0) without
  # which the wxWidgets DLLs fail to load on Windows.
  enable_language(RC)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# MinGW hides M_PI etc. under -std=c++17; _USE_MATH_DEFINES brings them back.
if(MINGW OR MSVC)
  add_compile_definitions(_USE_MATH_DEFINES)
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

if(ENVLP_DEPS_PREFIX)
  list(PREPEND CMAKE_PREFIX_PATH "${ENVLP_DEPS_PREFIX}")
  # pkg-config needs the prefix's .pc files on its search path.
  if(EXISTS "${ENVLP_DEPS_PREFIX}/lib/pkgconfig")
    set(ENV{PKG_CONFIG_PATH} "${ENVLP_DEPS_PREFIX}/lib/pkgconfig"
        "$ENV{PKG_CONFIG_PATH}")
  elseif(EXISTS "${ENVLP_DEPS_PREFIX}/lib64/pkgconfig")
    set(ENV{PKG_CONFIG_PATH} "${ENVLP_DEPS_PREFIX}/lib64/pkgconfig"
        "$ENV{PKG_CONFIG_PATH}")
  endif()
  message(STATUS "ENVLP: using the local dependency prefix ${ENVLP_DEPS_PREFIX}")
endif()

# ---------------------------------------------------------------------------
# Dependencies (pkg-config is how all three are found)
# ---------------------------------------------------------------------------
find_package(PkgConfig REQUIRED)

pkg_check_modules(GINAC QUIET IMPORTED_TARGET ginac)
if(NOT GINAC_FOUND AND ENVLP_DEPS_PREFIX)
  # No .pc file (or pkg-config could not read it): look in the prefix directly.
  find_path(GINAC_INCLUDE_DIR NAMES ginac/ginac.h
            HINTS "${ENVLP_DEPS_PREFIX}/include")
  find_library(GINAC_LIBRARY NAMES ginac
               HINTS "${ENVLP_DEPS_PREFIX}/lib" "${ENVLP_DEPS_PREFIX}/lib64")
  find_path(CLN_INCLUDE_DIR NAMES cln/cln.h
            HINTS "${ENVLP_DEPS_PREFIX}/include")
  find_library(CLN_LIBRARY NAMES cln
               HINTS "${ENVLP_DEPS_PREFIX}/lib" "${ENVLP_DEPS_PREFIX}/lib64")
  find_path(GMP_INCLUDE_DIR NAMES gmp.h
            HINTS "${ENVLP_DEPS_PREFIX}/include")
  find_library(GMP_LIBRARY NAMES gmp
               HINTS "${ENVLP_DEPS_PREFIX}/lib" "${ENVLP_DEPS_PREFIX}/lib64")
  if(GINAC_INCLUDE_DIR AND GINAC_LIBRARY AND CLN_INCLUDE_DIR AND CLN_LIBRARY
     AND GMP_INCLUDE_DIR AND GMP_LIBRARY)
    add_library(envlp_ginac INTERFACE IMPORTED)
    set_target_properties(envlp_ginac PROPERTIES
      INTERFACE_INCLUDE_DIRECTORIES
        "${GINAC_INCLUDE_DIR};${CLN_INCLUDE_DIR};${GMP_INCLUDE_DIR}"
      INTERFACE_LINK_LIBRARIES
        "${GINAC_LIBRARY};${CLN_LIBRARY};${GMP_LIBRARY}")
    set(ENVLP_GINAC_TARGET envlp_ginac)
  endif()
endif()
if(NOT DEFINED ENVLP_GINAC_TARGET)
  if(NOT GINAC_FOUND)
    message(FATAL_ERROR
      "GiNaC not found. Install it (Debian/Ubuntu: libginac-dev; Fedora: "
      "giNaC-devel; macOS: build it with tools/build_deps.sh and pass "
      "-DENVLP_DEPS_PREFIX=<prefix>).")
  endif()
  set(ENVLP_GINAC_TARGET PkgConfig::GINAC)
endif()

# cln (GiNaC's backend) keeps -lgmp in Libs.private -- only surfaced by
# pkg-config --static -- so add GMP to the link explicitly.
pkg_check_modules(GMP QUIET IMPORTED_TARGET gmp)
if(TARGET PkgConfig::GMP)
  set(ENVLP_GMP_TARGET PkgConfig::GMP)
else()
  set(ENVLP_GMP_TARGET gmp)
endif()

pkg_search_module(LUA QUIET IMPORTED_TARGET lua lua5.4 lua-5.4 lua54 lua5.3 lua53)
if(NOT LUA_FOUND AND ENVLP_DEPS_PREFIX)
  find_path(LUA_INCLUDE_DIR NAMES lua.h
            HINTS "${ENVLP_DEPS_PREFIX}/include"
            PATH_SUFFIXES lua5.4 lua54 lua5.3 lua53 lua)
  find_library(LUA_LIBRARY NAMES lua54 lua5.4 lua53 lua5.3 lua
               HINTS "${ENVLP_DEPS_PREFIX}/lib" "${ENVLP_DEPS_PREFIX}/lib64")
  if(LUA_INCLUDE_DIR AND LUA_LIBRARY)
    set(LUA_FOUND TRUE)
  endif()
endif()
if(LUA_FOUND)
  if(TARGET PkgConfig::LUA)
    set(ENVLP_LUA_TARGET PkgConfig::LUA)
  else()
    add_library(ENVLP_lua UNKNOWN IMPORTED)
    set_target_properties(ENVLP_lua PROPERTIES
      IMPORTED_LOCATION "${LUA_LIBRARY}"
      INTERFACE_INCLUDE_DIRECTORIES "${LUA_INCLUDE_DIR}")
    set(ENVLP_LUA_TARGET ENVLP_lua)
  endif()
else()
  message(FATAL_ERROR
    "Lua not found. Install it (Debian/Ubuntu: liblua5.4-dev; Fedora: "
    "lua-devel; macOS: brew install lua) or build it into the local prefix.")
endif()

# wxWidgets: MSYS2 ships a CMake config package (wx::core, ...) alongside a
# wx-config shell script that native CMake cannot execute -- so prefer CONFIG
# mode, fall back to the classic FindwxWidgets module.
# The webview component is what the Math and Plot panels run in: on Windows it
# is the Chromium (Edge/WebView2) backend, on Linux WebKit2GTK, on macOS
# WKWebView. It ships with wxWidgets, but on Linux it needs the webkit2gtk
# development package (libwebkit2gtk-4.0-dev / webkit2gtk4-devel).
set(ENVLP_WX_COMPONENTS core base aui adv webview)
find_package(wxWidgets CONFIG QUIET COMPONENTS ${ENVLP_WX_COMPONENTS})
if(wxWidgets_FOUND)
  if(NOT wxWidgets_LIBRARIES)
    set(wxWidgets_LIBRARIES wx::core wx::base wx::aui wx::adv)
    if(TARGET wx::webview)
      list(APPEND wxWidgets_LIBRARIES wx::webview)
    endif()
  endif()
else()
  find_package(wxWidgets REQUIRED COMPONENTS ${ENVLP_WX_COMPONENTS})
  include(${wxWidgets_USE_FILE})
endif()
# Some wx builds expose the webview target only via the config package; link
# it explicitly when present so the Math tab's wxWebView resolves.
if(TARGET wx::webview)
  list(APPEND ENVLP_WX_WEBVIEW wx::webview)
endif()

# ---------------------------------------------------------------------------
# envlpcore: GiNaC symbolic engine (no GUI dependencies)
# ---------------------------------------------------------------------------
add_library(envlpcore STATIC
  src/core/Eng.cpp
  src/core/Netlist.cpp
  src/core/Par.cpp
  src/core/MNA.cpp
  src/core/Solver.cpp
  src/core/Prune.cpp
  src/core/LowEntropy.cpp
  src/core/Analysis.cpp
  src/core/Print.cpp
  src/core/Engine.cpp
  src/core/SpiceModel.cpp
  src/core/DcNumeric.cpp
)
target_include_directories(envlpcore PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(envlpcore PUBLIC ${ENVLP_GINAC_TARGET} ${ENVLP_GMP_TARGET})
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(envlpcore PRIVATE -Wall -Wextra)
endif()

# ---------------------------------------------------------------------------
# envlpscript: Lua VM + analysis/plot API
# ---------------------------------------------------------------------------
add_library(envlpscript STATIC
  src/script/LuaVm.cpp
)
target_include_directories(envlpscript PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(envlpscript PUBLIC envlpcore ${ENVLP_LUA_TARGET})

# ---------------------------------------------------------------------------
# ENVLP: wxWidgets GUI application
# ---------------------------------------------------------------------------
set(ENVLP_SOURCES
  src/app/App.cpp
  src/app/MainFrame.cpp
  src/app/FlatButton.cpp
  src/app/Document.cpp
  src/app/SymbolGeom.cpp
  src/app/Symbols.cpp
  src/app/SymbolDraw.cpp
  src/app/SchematicCanvas.cpp
  src/app/PalettePanel.cpp
  src/app/PropertiesPanel.cpp
  src/app/AnalysisPanel.cpp
  src/app/AnalysisResultsFrame.cpp
  src/app/LatexRender.cpp
  src/app/MathPanel.cpp
  src/app/ResultsPanel.cpp
  src/app/BodePanel.cpp
  src/app/LuaConsole.cpp
)

set(ENVLP_PUBLISHER "sambady929" CACHE STRING "Publisher shown in file metadata")
set(ENVLP_COPYRIGHT "MIT License" CACHE STRING "Copyright string")

if(WIN32)
  # Windows resource metadata: a 4-part version (n.0.0.0) and a dotted string.
  set(ENVLP_VER_COMMA "${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0")
  set(ENVLP_VER_STR   "${PROJECT_VERSION}.0")
  # A 4-part version for the assembly manifest.
  set(ENVLP_VER_4 "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}.${PROJECT_VERSION_PATCH}.0")
  # The .rc and the manifest are generated so the version/publisher live in one
  # place (the project() version). Both land in the build dir; the .rc refers to
  # the manifest by file name, so they must sit together.
  configure_file(src/app/ENVLP.rc.in       ${CMAKE_BINARY_DIR}/ENVLP.rc @ONLY)
  configure_file(src/app/ENVLP.manifest.in ${CMAKE_BINARY_DIR}/ENVLP.manifest @ONLY)
  # The .rc references the icon by relative name, so it must sit in the build dir.
  configure_file(src/app/ENVLP.ico ${CMAKE_BINARY_DIR}/ENVLP.ico COPYONLY)
  list(APPEND ENVLP_SOURCES
    ${CMAKE_BINARY_DIR}/ENVLP.rc
    ${CMAKE_BINARY_DIR}/ENVLP.manifest
    src/app/ENVLP.ico)
  # The icon file is referenced relative to the generated .rc.
  set_source_files_properties(${CMAKE_BINARY_DIR}/ENVLP.rc PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/app/ENVLP.ico")
  add_executable(ENVLP WIN32 ${ENVLP_SOURCES})
elseif(APPLE)
  # A macOS application bundle: Contents/MacOS/ENVLP plus Contents/Resources.
  add_executable(ENVLP MACOSX_BUNDLE ${ENVLP_SOURCES})
  set_target_properties(ENVLP PROPERTIES
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/src/app/Info.plist.in"
    # No MACOSX_BUNDLE_ICON_FILE: it expects a .icns name inside
    # Contents/Resources, and the repo only carries a .png -- declaring it
    # pointed at an absolute .png path declared nothing. Ship an .icns and add
    # the property back if a bundle icon is ever wanted.
    MACOSX_BUNDLE_BUNDLE_NAME "ENVLP"
    MACOSX_BUNDLE_GUI_IDENTIFIER "org.envlp.ENVLP"
    MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
    MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}")
else()
  add_executable(ENVLP ${ENVLP_SOURCES})
endif()

target_include_directories(ENVLP PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
if(NOT TARGET wx::core)
  target_link_libraries(ENVLP PRIVATE envlpcore envlpscript
                        ${wxWidgets_LIBRARIES} ${ENVLP_WX_WEBVIEW})
else()
  target_link_libraries(ENVLP PRIVATE envlpcore envlpscript wx::core wx::base
                         wx::aui wx::adv ${ENVLP_WX_WEBVIEW})
endif()

# MathJax (the typesetting engine the Math tab runs in its web view) and Plotly
# are vendored under resources/ and copied next to the executable; the panels
# read them at run time and fall back to the built-in renderer if missing.
# WebView2Loader.dll is what lets wxWidgets use the Chromium (Edge/WebView2)
# backend at all -- without it the web view silently degrades to the legacy IE
# engine, where MathJax cannot run. It is a Windows-only file; on Linux and
# macOS the web view uses WebKit2GTK / WKWebView and needs no loader.
add_custom_command(TARGET ENVLP POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory
          "$<TARGET_FILE_DIR:ENVLP>/mathjax"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${CMAKE_CURRENT_SOURCE_DIR}/resources/mathjax/tex-svg.js"
          "$<TARGET_FILE_DIR:ENVLP>/mathjax/tex-svg.js"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${CMAKE_CURRENT_SOURCE_DIR}/resources/ENVLP.png"
          "$<TARGET_FILE_DIR:ENVLP>/ENVLP.png"
  COMMAND ${CMAKE_COMMAND} -E make_directory
          "$<TARGET_FILE_DIR:ENVLP>/plotly"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${CMAKE_CURRENT_SOURCE_DIR}/resources/plotly/plotly-basic.min.js"
          "$<TARGET_FILE_DIR:ENVLP>/plotly/plotly-basic.min.js"
  COMMENT "Staging MathJax, Plotly and the application icon")
if(WIN32)
  add_custom_command(TARGET ENVLP POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/webview2/x64/WebView2Loader.dll"
            "$<TARGET_FILE_DIR:ENVLP>/WebView2Loader.dll"
    COMMENT "Staging the WebView2 loader")
endif()

# ---------------------------------------------------------------------------
# Installing
# ---------------------------------------------------------------------------
# The app finds its assets next to the executable, so they are installed there
# too (inside the bundle on macOS, where the lookup also tries ../Resources).
if(WIN32)
  set(ENVLP_ASSET_DIR ".")
elseif(APPLE)
  set(ENVLP_ASSET_DIR "ENVLP.app/Contents/Resources")
else()
  set(ENVLP_ASSET_DIR "bin")
endif()

if(WIN32)
  install(TARGETS ENVLP RUNTIME DESTINATION .)
else()
  install(TARGETS ENVLP RUNTIME DESTINATION bin BUNDLE DESTINATION .)
endif()
install(FILES resources/ENVLP.png
        DESTINATION ${ENVLP_ASSET_DIR})
install(FILES resources/mathjax/tex-svg.js
        DESTINATION ${ENVLP_ASSET_DIR}/mathjax)
install(FILES resources/plotly/plotly-basic.min.js
        DESTINATION ${ENVLP_ASSET_DIR}/plotly)
# Every example circuit and the model library travel with the install -- the
# glob keeps this list in sync as examples are added (re-run cmake after
# adding files).
file(GLOB ENVLP_EXAMPLES
     "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.scx"
     "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.envlp"
     "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.lib")
install(FILES ${ENVLP_EXAMPLES}
        DESTINATION share/envlp/examples)

# ---------------------------------------------------------------------------
# Tests (optional: the tests directory is not part of the public source tree)
# ---------------------------------------------------------------------------
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt)
  enable_testing()
  add_subdirectory(tests)
endif()
