cmake_minimum_required(VERSION 3.16)
project(remmina-plugin-applehp VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)

pkg_check_modules(GTK3 REQUIRED IMPORTED_TARGET gtk+-3.0)
pkg_check_modules(EPOXY REQUIRED IMPORTED_TARGET epoxy)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavcodec libavutil libswscale)
pkg_check_modules(LIBVA REQUIRED IMPORTED_TARGET libva)
pkg_check_modules(LIBDRM REQUIRED IMPORTED_TARGET libdrm)

find_path(REMMINA_INCLUDE_DIR
	NAMES remmina/plugin.h
	PATHS /usr/include /usr/local/include
	REQUIRED
)

find_program(GO_EXECUTABLE
	NAMES go
	HINTS "$ENV{HOME}/.local/go/bin" /usr/local/go/bin
	REQUIRED
)

set(GO_BRIDGE_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/go")
set(GO_BRIDGE_OUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/go")
file(MAKE_DIRECTORY "${GO_BRIDGE_OUT_DIR}")
set(GO_BRIDGE_ARCHIVE "${GO_BRIDGE_OUT_DIR}/libapplehp_bridge.a")
set(GO_BRIDGE_HEADER  "${GO_BRIDGE_OUT_DIR}/libapplehp_bridge.h")

add_custom_command(
	OUTPUT "${GO_BRIDGE_ARCHIVE}" "${GO_BRIDGE_HEADER}"
	COMMAND "${CMAKE_COMMAND}" -E make_directory "${GO_BRIDGE_OUT_DIR}"
	COMMAND "${CMAKE_COMMAND}" -E env CGO_ENABLED=1 CGO_CFLAGS=-fPIC
		"${GO_EXECUTABLE}" build -buildmode=c-archive
		-o "${GO_BRIDGE_ARCHIVE}" .
	WORKING_DIRECTORY "${GO_BRIDGE_SRC_DIR}"
	DEPENDS
		"${GO_BRIDGE_SRC_DIR}/go.mod"
		"${GO_BRIDGE_SRC_DIR}/go.sum"
		"${GO_BRIDGE_SRC_DIR}/bridge.go"
		"${GO_BRIDGE_SRC_DIR}/bridge_types.h"
	COMMENT "Building Go cgo archive libapplehp_bridge.a"
	VERBATIM
)

add_custom_target(applehp_bridge_build DEPENDS "${GO_BRIDGE_ARCHIVE}" "${GO_BRIDGE_HEADER}")

add_library(applehp_bridge STATIC IMPORTED GLOBAL)
set_target_properties(applehp_bridge PROPERTIES
	IMPORTED_LOCATION "${GO_BRIDGE_ARCHIVE}"
	INTERFACE_INCLUDE_DIRECTORIES "${GO_BRIDGE_OUT_DIR};${GO_BRIDGE_SRC_DIR}"
)
add_dependencies(applehp_bridge applehp_bridge_build)

set(APPLEHP_WARN_FLAGS -Wall -Wextra -Werror)

# Core FFmpeg HEVC/H.264 decoder (VAAPI hardware with software fallback)
add_library(applehp_decoder STATIC
	src/decoder.c
)
set_target_properties(applehp_decoder PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(applehp_decoder PUBLIC
	"${CMAKE_CURRENT_SOURCE_DIR}/src"
	"${GO_BRIDGE_SRC_DIR}"
)
target_link_libraries(applehp_decoder PUBLIC
	PkgConfig::FFMPEG
	PkgConfig::LIBVA
	PkgConfig::LIBDRM
)
target_compile_options(applehp_decoder PRIVATE ${APPLEHP_WARN_FLAGS})

# Remmina protocol plugin shared module
add_library(remmina-plugin-applehp MODULE
	src/plugin.c
	src/keymap.c
)
set_target_properties(remmina-plugin-applehp PROPERTIES
	PREFIX ""
	OUTPUT_NAME "remmina-plugin-applehp"
)
target_include_directories(remmina-plugin-applehp PRIVATE
	"${CMAKE_CURRENT_SOURCE_DIR}/src"
	"${REMMINA_INCLUDE_DIR}"
)
target_link_libraries(remmina-plugin-applehp PRIVATE
	applehp_decoder
	applehp_bridge
	PkgConfig::GTK3
	PkgConfig::EPOXY
	PkgConfig::LIBDRM
	Threads::Threads
	m
)
target_compile_options(remmina-plugin-applehp PRIVATE ${APPLEHP_WARN_FLAGS})

# Headless verification binary built from the same core
add_executable(applehp-test
	src/headless_test.c
)
target_include_directories(applehp-test PRIVATE
	"${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_link_libraries(applehp-test PRIVATE
	applehp_decoder
	applehp_bridge
	Threads::Threads
)
target_compile_options(applehp-test PRIVATE ${APPLEHP_WARN_FLAGS})
