cmake_minimum_required(VERSION 3.21)
project(tailview VERSION 0.1.20 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# One private header: the window's Wayland surface, for the shortcuts inhibitor.
set(QT_NO_PRIVATE_MODULE_WARNING ON)
find_package(Qt6 REQUIRED COMPONENTS Core Gui GuiPrivate Network Qml Quick QuickControls2 DBus Test)
find_package(PkgConfig REQUIRED)
# The viewer shows a picture from where the GPU decoded it. Where the desktop
# doesn't, OpenGL does: EGL makes the dmabufs textures.
pkg_check_modules(EGL REQUIRED IMPORTED_TARGET egl libdrm)

# The host side: screens captured into GPU buffers (gbm, libdrm), keys typed
# through the desktop's own keymap (xkbcommon), and pictures converted for the
# GPU's encoder (libva).
pkg_check_modules(HOSTLIBS REQUIRED IMPORTED_TARGET gbm libdrm xkbcommon libva)

# The sound: Opus over the network, and PipeWire at both ends of it.
pkg_check_modules(SOUND REQUIRED IMPORTED_TARGET opus libpipewire-0.3)

# Wayland protocols. The viewer asks Hyprland to pass Super chords on to the
# remote desktop (keyboard-shortcuts-inhibit), to move the pointer where that
# one's went (pointer-warp), and to show the pictures as the GPU decoded them
# (linux-dmabuf, viewporter, color-representation); the host copies its screens
# (wlr-screencopy into linux-dmabuf buffers) and types and points on them
# (virtual keyboard and pointer). Both share their clipboard (ext-data-control).
# The wlroots ones live in protocols/.
pkg_check_modules(WAYLAND REQUIRED IMPORTED_TARGET wayland-client)
pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
set(protocol_sources)
foreach(xml
    ${WAYLAND_PROTOCOLS_DIR}/unstable/keyboard-shortcuts-inhibit/keyboard-shortcuts-inhibit-unstable-v1.xml
    ${WAYLAND_PROTOCOLS_DIR}/stable/linux-dmabuf/linux-dmabuf-v1.xml
    ${WAYLAND_PROTOCOLS_DIR}/stable/viewporter/viewporter.xml
    ${WAYLAND_PROTOCOLS_DIR}/staging/color-representation/color-representation-v1.xml
    ${WAYLAND_PROTOCOLS_DIR}/staging/ext-data-control/ext-data-control-v1.xml
    ${CMAKE_SOURCE_DIR}/protocols/pointer-warp-v1.xml
    ${CMAKE_SOURCE_DIR}/protocols/wlr-screencopy-unstable-v1.xml
    ${CMAKE_SOURCE_DIR}/protocols/wlr-virtual-pointer-unstable-v1.xml
    ${CMAKE_SOURCE_DIR}/protocols/virtual-keyboard-unstable-v1.xml)
  get_filename_component(protocol ${xml} NAME_WE)
  set(header ${CMAKE_BINARY_DIR}/${protocol}-client-protocol.h)
  set(code ${CMAKE_BINARY_DIR}/${protocol}-protocol.c)
  add_custom_command(OUTPUT ${header} COMMAND ${WAYLAND_SCANNER} client-header ${xml} ${header} DEPENDS ${xml})
  add_custom_command(OUTPUT ${code} COMMAND ${WAYLAND_SCANNER} private-code ${xml} ${code} DEPENDS ${xml})
  list(APPEND protocol_sources ${header} ${code})
endforeach()

# WebRTC without a browser. Arch packages an older libdatachannel than the
# media handler API this needs, so a pinned copy is built into the binary.
include(FetchContent)
set(NO_WEBSOCKET ON CACHE BOOL "" FORCE)
set(NO_EXAMPLES ON CACHE BOOL "" FORCE)
set(NO_TESTS ON CACHE BOOL "" FORCE)
set(USE_GNUTLS OFF CACHE BOOL "" FORCE)
set(USE_NICE OFF CACHE BOOL "" FORCE)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
FetchContent_Declare(libdatachannel
  GIT_REPOSITORY https://github.com/paullouisageneau/libdatachannel.git
  GIT_TAG v0.25.0
  GIT_SHALLOW TRUE
  EXCLUDE_FROM_ALL)
FetchContent_MakeAvailable(libdatachannel)

# A GPU that VA-API can't encode on does it through Vulkan, with a shader that
# turns the screen into video's colors. Only the headers are needed: the
# library is opened when there is one. Later headers lack a name that FFmpeg 9.1
# asks for.
FetchContent_Declare(vulkan_headers
  GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
  GIT_TAG v1.4.366
  GIT_SHALLOW TRUE
  EXCLUDE_FROM_ALL)
FetchContent_MakeAvailable(vulkan_headers)
find_program(GLSLANG glslang REQUIRED)
set(shader ${CMAKE_BINARY_DIR}/nv12-shader.h)
add_custom_command(OUTPUT ${shader}
  COMMAND ${GLSLANG} -V --quiet --target-env vulkan1.3 --vn nv12_shader -o ${shader} ${CMAKE_SOURCE_DIR}/src/nv12.comp
  DEPENDS src/nv12.comp)

# The decoder and encoder link libav themselves: a remote screen needs one
# picture out per frame in, with no queue in between, which the ffmpeg tool
# can't give. A distribution's FFmpeg loads some sixty libraries for codecs
# nobody sends here, into every Tailview process, so a pinned copy with the few
# that are used is built into the binary. The patch has it take less memory for
# a picture (patches/ffmpeg-memory.patch).
pkg_check_modules(CODECS REQUIRED IMPORTED_TARGET libva libva-drm libdrm x264 x265)
find_package(Threads REQUIRED)
find_program(NASM nasm REQUIRED)
find_program(MAKE NAMES gmake make REQUIRED)
find_program(PATCH patch REQUIRED)
include(ExternalProject)
include(ProcessorCount)
ProcessorCount(processors)
set(ffmpeg ${CMAKE_BINARY_DIR}/ffmpeg)
set(ffmpeg_libraries ${ffmpeg}/lib/libavcodec.a ${ffmpeg}/lib/libswscale.a ${ffmpeg}/lib/libavutil.a)
ExternalProject_Add(ffmpeg_build
  URL https://ffmpeg.org/releases/ffmpeg-9.1.tar.xz
  URL_HASH SHA256=1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  PATCH_COMMAND ${PATCH} -p1 -i ${CMAKE_SOURCE_DIR}/patches/ffmpeg-memory.patch
  CONFIGURE_COMMAND <SOURCE_DIR>/configure --prefix=${ffmpeg} --cc=${CMAKE_C_COMPILER} --x86asmexe=${NASM}
    --disable-everything --disable-autodetect --disable-programs --disable-doc --disable-debug
    --disable-avformat --disable-avfilter --disable-avdevice --disable-swresample --disable-network
    --enable-pic --enable-gpl --enable-libdrm --enable-vaapi --enable-vulkan --enable-libx264 --enable-libx265
    --enable-decoder=h264,hevc --enable-hwaccel=h264_vaapi,hevc_vaapi
    --enable-encoder=h264_vaapi,hevc_vaapi,h264_vulkan,hevc_vulkan,libx264,libx265
    "--extra-cflags=-I${vulkan_headers_SOURCE_DIR}/include"
  BUILD_COMMAND ${MAKE} -j${processors}
  INSTALL_COMMAND ${MAKE} install
  BUILD_BYPRODUCTS ${ffmpeg_libraries}
  LOG_CONFIGURE TRUE LOG_BUILD TRUE LOG_INSTALL TRUE LOG_OUTPUT_ON_FAILURE TRUE)
file(MAKE_DIRECTORY ${ffmpeg}/include)
add_library(ffmpeg INTERFACE)
add_dependencies(ffmpeg ffmpeg_build)
target_include_directories(ffmpeg SYSTEM INTERFACE ${ffmpeg}/include)
target_link_libraries(ffmpeg INTERFACE ${ffmpeg_libraries} PkgConfig::CODECS Threads::Threads ${CMAKE_DL_LIBS} m)

# What runs on an Android device: scrcpy's own server, as its release has it.
# It is copied there for as long as it is watched, so it goes in the binary.
set(SCRCPY_VERSION 5.2)
set(scrcpy_server ${CMAKE_BINARY_DIR}/scrcpy/scrcpy-server)
file(DOWNLOAD
  https://github.com/Genymobile/scrcpy/releases/download/v${SCRCPY_VERSION}/scrcpy-server-v${SCRCPY_VERSION}
  ${scrcpy_server}
  EXPECTED_HASH SHA256=24c077cb675b72adfa759e9d46a561585201a999fba172e196de85c71aae7e56
  TLS_VERIFY ON)

# Everything but the programs' mains, shared by them and the tests, so
# each source compiles once and a new file in src/ needs no line here.
file(GLOB tailview_sources CONFIGURE_DEPENDS src/*.cpp src/*.h)
list(FILTER tailview_sources EXCLUDE REGEX "/(main|hostmain|screenmain|clipboardmain)\\.cpp$")
add_library(tailview_core STATIC ${tailview_sources} ${protocol_sources} ${shader})
target_include_directories(tailview_core PUBLIC src ${CMAKE_BINARY_DIR})
target_link_libraries(tailview_core PUBLIC
  Qt6::Core Qt6::Gui Qt6::GuiPrivate Qt6::Network Qt6::Qml Qt6::Quick Qt6::QuickControls2 Qt6::DBus
  ffmpeg PkgConfig::EGL PkgConfig::WAYLAND PkgConfig::HOSTLIBS PkgConfig::SOUND LibDataChannel::LibDataChannelStatic
  Vulkan::Headers ${CMAKE_DL_LIBS})
target_compile_options(tailview_core PUBLIC $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra>)
target_compile_definitions(tailview_core PUBLIC
  TAILVIEW_VERSION="${PROJECT_VERSION}" SCRCPY_VERSION="${SCRCPY_VERSION}")

# Four programs (src/programs.h), each with what it takes of that and with the
# libraries those parts need. A source brings in its own class's moc code, at
# its end, and not everyone's.
add_link_options(-Wl,--as-needed)
add_executable(tailview src/main.cpp src/resources.qrc)
add_executable(tailview-host src/hostmain.cpp)
add_executable(tailview-screen src/screenmain.cpp)
add_executable(tailview-clipboard src/clipboardmain.cpp)
foreach(program tailview tailview-host tailview-screen tailview-clipboard)
  target_link_libraries(${program} PRIVATE tailview_core)
endforeach()

# The tests load the real Main.qml, so they carry the resources too.
enable_testing()
add_executable(tailview_tests tests/tailview_tests.cpp src/resources.qrc)
target_link_libraries(tailview_tests PRIVATE tailview_core Qt6::Test)
add_dependencies(tailview_tests tailview-screen)
add_test(NAME tailview_tests COMMAND tailview_tests)
set_tests_properties(tailview_tests PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)

foreach(program tailview tailview_tests)
  qt_add_resources(${program} scrcpy PREFIX / BASE ${CMAKE_BINARY_DIR}/scrcpy FILES ${scrcpy_server})
endforeach()

# `cmake --install build --prefix ~/.local` puts the app in the launcher
# before it is packaged; a package installs the same files under /usr.
include(GNUInstallDirs)
install(TARGETS tailview RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(TARGETS tailview-host tailview-screen tailview-clipboard RUNTIME DESTINATION libexec/tailview)
install(FILES share/tailview.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES share/tailview.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/tailview)
install(FILES licenses/scrcpy licenses/ffmpeg DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/tailview)
