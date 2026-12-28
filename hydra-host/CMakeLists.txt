cmake_minimum_required(VERSION 3.20)
project(hydra_viewport_host CXX)

# Takes the libraries from CMAKE_PREFIX_PATH: OpenUSD 26 with GPU imaging, OpenImageIO and OpenColorIO, or an install of
# PrismRT, which names the ones that it was built with.

# OpenUSD's garch links OpenGL::GL without finding OpenGL: find it first.
if(WIN32 OR APPLE)
  find_package(OpenGL REQUIRED)
else()
  find_package(OpenGL REQUIRED COMPONENTS OpenGL EGL)
endif()
find_package(Prism CONFIG QUIET COMPONENTS usd io)
if(Prism_FOUND)
  message(STATUS "Libraries of the PrismRT in ${Prism_DIR}")
elseif(NOT Prism_NOT_FOUND_MESSAGE)  # there is none
  find_package(pxr CONFIG QUIET)
  find_package(OpenImageIO CONFIG QUIET)
endif()
find_package(OpenColorIO CONFIG QUIET)
find_package(Threads REQUIRED)

# One message for everything that is missing, with the reasons that the packages give.
set(missing)
set(reasons)
foreach(package Prism pxr OpenImageIO OpenColorIO)
  if(${package}_NOT_FOUND_MESSAGE)
    string(APPEND reasons "\n${${package}_NOT_FOUND_MESSAGE}")
  endif()
  if(NOT ${package}_FOUND AND NOT package STREQUAL "Prism")
    list(APPEND missing ${package})
  endif()
endforeach()
if(DEFINED Python3_FOUND AND NOT Python3_FOUND)
  string(APPEND reasons "\nOpenUSD needs the Python that it was built with: set Python3_ROOT_DIR to the folder of that Python.")
endif()
if(Prism_NOT_FOUND_MESSAGE)
  message(FATAL_ERROR "The PrismRT in ${Prism_DIR} cannot be used.${reasons}")
elseif(missing)
  list(JOIN missing ", " missing)
  message(FATAL_ERROR "Not found: ${missing}. CMAKE_PREFIX_PATH needs the installs of OpenUSD (pxr), OpenImageIO and "
    "OpenColorIO, or one of PrismRT.${reasons}")
endif()
find_path(HDX_INCLUDE_DIR pxr/imaging/hdx/tokens.h PATHS ${PXR_INCLUDE_DIRS} NO_DEFAULT_PATH)
if(NOT HDX_INCLUDE_DIR)
  message(FATAL_ERROR "The OpenUSD in ${pxr_DIR} was built without GPU imaging.")
endif()
set(USD_LIBS ${PXR_LIBRARIES})
list(FILTER USD_LIBS EXCLUDE REGEX "usdviewq")

if(WIN32)
  set(GL_CONTEXT_SRC src/gl_context.cpp src/gl_context_wgl.cpp)
  # D3D lives in the bridge file; the core stays Hydra-only.
  set(BRIDGE_SRC src/viewport_bridge.cpp)
  # Narrow strings are UTF-8, as OpenUSD expects them: arguments and file names keep every character.
  set(MANIFEST src/utf8.manifest)
  set(OS_LIBS opengl32 user32 gdi32 d3d11 dxgi)
elseif(APPLE)
  set(GL_CONTEXT_SRC src/gl_context_none.cpp)
  set(BRIDGE_SRC)
  set(OS_LIBS)
else()
  set(GL_CONTEXT_SRC src/gl_context.cpp src/gl_context_egl.cpp)
  set(BRIDGE_SRC)
  set(OS_LIBS OpenGL::OpenGL OpenGL::EGL)
endif()

add_library(hydra_host_core STATIC ${GL_CONTEXT_SRC} src/render_control.cpp src/hydra_host.cpp src/fullscreen_pass.cpp src/ocio_check.cpp
    src/selection_outline.cpp)
# Front end for the viewport surface.
add_subdirectory(../surface/producer "${CMAKE_BINARY_DIR}/producer")
add_executable(hydra_viewport_host src/hydra_viewport_host.cpp ${BRIDGE_SRC} src/viewport_readback.cpp src/camera_manip.cpp src/image_io.cpp ${MANIFEST})
add_executable(nodegraph_repro repro/nodegraph_repro.cpp)

# Unit tests. They draw nothing and open no window.
add_executable(aov_display_test test/aov_display_test.cpp)
add_executable(camera_pose_test test/camera_pose_test.cpp src/camera_manip.cpp)
add_executable(image_io_test test/image_io_test.cpp src/image_io.cpp)
add_executable(ocio_check_test test/ocio_check_test.cpp)
add_executable(settings_prim_test test/settings_prim_test.cpp)
set(UNIT_TESTS aov_display_test camera_pose_test image_io_test ocio_check_test settings_prim_test)
enable_testing()
foreach(t ${UNIT_TESTS})
  add_test(NAME ${t} COMMAND ${t})
endforeach()
add_test(NAME hydra_viewport_host_help COMMAND hydra_viewport_host --help)
# Draws into textures, without a window. Skipped where there is no usable graphics driver.
add_executable(fullscreen_pass_test test/fullscreen_pass_test.cpp)
add_test(NAME fullscreen_pass_test COMMAND fullscreen_pass_test)
set_tests_properties(fullscreen_pass_test PROPERTIES LABELS gpu SKIP_RETURN_CODE 77)

foreach(t hydra_host_core hydra_viewport_host nodegraph_repro fullscreen_pass_test ${UNIT_TESTS})
  target_compile_features(${t} PRIVATE cxx_std_17)
  target_compile_definitions(${t} PRIVATE PXR_BOOST_PYTHON_NO_PY_SIGNATURES)
  target_include_directories(${t} PRIVATE src)
  target_include_directories(${t} SYSTEM PRIVATE ${PXR_INCLUDE_DIRS})
  if(MSVC)
    target_compile_definitions(${t} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _USE_MATH_DEFINES Py_NO_LINK_LIB __TBB_NO_IMPLICIT_LINKAGE=1)
    target_compile_options(${t} PRIVATE /bigobj /permissive- /Zc:inline /EHsc /utf-8 /wd4244 /wd4267 /wd4305 /wd4996 /wd4003)
  else()
    target_compile_options(${t} PRIVATE -Wall -Wextra)
  endif()
endforeach()
target_link_libraries(hydra_host_core PUBLIC ${USD_LIBS} ${OS_LIBS} OpenColorIO::OpenColorIO)
target_link_libraries(hydra_viewport_host PRIVATE hydra_host_core hydra_viewport_producer OpenImageIO::OpenImageIO
    Threads::Threads)
target_link_libraries(nodegraph_repro PRIVATE ${USD_LIBS} ${OS_LIBS})
target_link_libraries(camera_pose_test PRIVATE ${USD_LIBS} ${OS_LIBS} hydra_viewport_producer)
target_link_libraries(image_io_test PRIVATE OpenImageIO::OpenImageIO)
target_link_libraries(ocio_check_test PRIVATE hydra_host_core)
target_link_libraries(fullscreen_pass_test PRIVATE hydra_host_core)
target_link_libraries(settings_prim_test PRIVATE ${USD_LIBS} ${OS_LIBS})

# In the bin/ of a PrismRT package, the host loads the package's libraries wherever it is extracted. The build tree keeps
# its own run paths.
if(UNIX AND NOT APPLE)
  set_target_properties(hydra_viewport_host PROPERTIES
      INSTALL_RPATH "$ORIGIN/../lib;$ORIGIN/../usd/lib;$ORIGIN/../python/lib")
  install(TARGETS hydra_viewport_host RUNTIME DESTINATION bin)
endif()
