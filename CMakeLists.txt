cmake_minimum_required(VERSION 3.21)
project(VirtualBrowser LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

file(GLOB _cef_dirs "${CMAKE_CURRENT_SOURCE_DIR}/third_party/cef_binary_*")
list(GET _cef_dirs 0 CEF_ROOT_DEFAULT)
set(CEF_ROOT "${CEF_ROOT_DEFAULT}" CACHE PATH "Path to the CEF binary distribution")
set(CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH} "${CEF_ROOT}/cmake")

find_package(CEF REQUIRED)
ADD_LOGICAL_TARGET("libcef_lib" "${CEF_LIB_DEBUG}" "${CEF_LIB_RELEASE}")
add_subdirectory(${CEF_LIBCEF_DLL_WRAPPER_PATH} libcef_dll_wrapper)

SET_CEF_TARGET_OUT_DIR()

add_executable(virtual_browser WIN32
  src/main.cc
)

SET_EXECUTABLE_TARGET_PROPERTIES(virtual_browser)
target_compile_definitions(virtual_browser PRIVATE
  UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00 WINVER=0x0A00
)
target_link_libraries(virtual_browser PRIVATE
  libcef_lib
  libcef_dll_wrapper
  ${CEF_STANDARD_LIBS}
  ws2_32
  comctl32
  shell32
  user32
  gdi32
  winmm
  dwmapi
)

add_dependencies(virtual_browser libcef_dll_wrapper)

COPY_FILES("virtual_browser" "${CEF_BINARY_FILES}" "${CEF_BINARY_DIR}" "${CEF_TARGET_OUT_DIR}")
COPY_FILES("virtual_browser" "${CEF_RESOURCE_FILES}" "${CEF_RESOURCE_DIR}" "${CEF_TARGET_OUT_DIR}")

# Convenience: copy tests next to the executable so the built browser can run
# the local RogueLab acceptance pages without an extra setup step.
add_custom_command(TARGET virtual_browser POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_directory
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/rogue-lab"
          "${CEF_TARGET_OUT_DIR}/tests/rogue-lab"
  VERBATIM
)

PRINT_CEF_CONFIG()