cmake_minimum_required(VERSION 3.16)
project(wayRDP VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

option(BUILD_TESTING "Build wayRDP unit tests" ON)
include(CTest)

# Find Qt6 components
find_package(Qt6 REQUIRED COMPONENTS Core Gui DBus)
if(BUILD_TESTING)
    find_package(Qt6 REQUIRED COMPONENTS Test)
endif()

# Find KDE Frameworks components
find_package(KF6GuiAddons REQUIRED)

# Find PAM library
find_library(PAM_LIBRARY NAMES pam REQUIRED)

# We will use pkg-config to find FreeRDP, PipeWire and libei
find_package(PkgConfig REQUIRED)
pkg_check_modules(FREERDP REQUIRED IMPORTED_TARGET freerdp3 freerdp-server3 winpr3)
pkg_check_modules(LIBEI REQUIRED IMPORTED_TARGET libei-1.0)
pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
pkg_check_modules(SPA REQUIRED IMPORTED_TARGET libspa-0.2)
pkg_check_modules(LIBAV REQUIRED IMPORTED_TARGET libavcodec libavutil)
pkg_check_modules(LIBPULSE REQUIRED IMPORTED_TARGET libpulse)
pkg_check_modules(XKBCOMMON REQUIRED IMPORTED_TARGET xkbcommon)
pkg_check_modules(OPENSSL_CRYPTO REQUIRED IMPORTED_TARGET libcrypto)

find_path(KPIPEWIRE_INCLUDE_DIR NAMES pipewirebaseencodedstream.h PATH_SUFFIXES KPipeWire)
find_path(KF6GUIADDONS_INCLUDE_DIR NAMES KColorUtils PATH_SUFFIXES KF6/KGuiAddons)

include(CheckCXXSourceCompiles)

set(CMAKE_REQUIRED_INCLUDES ${LIBEI_INCLUDE_DIRS})
set(CMAKE_REQUIRED_LIBRARIES PkgConfig::LIBEI)
check_cxx_source_compiles("
    #include <libei.h>
    int main() {
        int cap = EI_DEVICE_CAP_TEXT;
        (void)cap;
        return 0;
    }
" HAVE_LIBEI_TEXT)

check_cxx_source_compiles("
    #include <libei.h>
    int main() {
        ei_disconnect(nullptr);
        return 0;
    }
" HAVE_LIBEI_DISCONNECT)

set(CMAKE_REQUIRED_INCLUDES ${KPIPEWIRE_INCLUDE_DIR})
set(CMAKE_REQUIRED_LIBRARIES KPipeWire Qt6::Core Qt6::Gui)
check_cxx_source_compiles("
    #include <pipewirebaseencodedstream.h>
    int main() {
        PipeWireBaseEncodedStream::ColorRange r = PipeWireBaseEncodedStream::ColorRange::Full;
        (void)r;
        return 0;
    }
" HAVE_KPIPEWIRE_COLOR_RANGE)

unset(CMAKE_REQUIRED_INCLUDES)
unset(CMAKE_REQUIRED_LIBRARIES)

set(CORE_SOURCES
    src/core/RdpServer.cpp
    src/core/AuthManager.cpp
    src/core/RdpCursorManager.cpp
    src/core/SystemInputSettings.cpp
    src/channels/RdpGfxChannel.cpp
    src/channels/RdpCliprdrChannel.cpp
    src/display/IVirtualDisplayBackend.cpp
    src/display/KWinVirtualDisplay.cpp
    src/input/EiConnection.cpp
    src/video/PipeWireStreamController.cpp
    src/audio/QtAudioController.cpp
    src/session/SessionLifecycleController.cpp
)

add_library(wayrdp_core STATIC ${CORE_SOURCES})

target_include_directories(wayrdp_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${KPIPEWIRE_INCLUDE_DIR}
    ${KF6GUIADDONS_INCLUDE_DIR}
    ${PIPEWIRE_INCLUDE_DIRS}
    ${SPA_INCLUDE_DIRS}
)

target_link_libraries(wayrdp_core PUBLIC
    Qt6::Core
    Qt6::Gui
    Qt6::DBus
    KF6::GuiAddons
    PkgConfig::FREERDP
    PkgConfig::LIBEI
    PkgConfig::PIPEWIRE
    ${PAM_LIBRARY}
    ${CMAKE_DL_LIBS}
    KPipeWire
    KPipeWireDmaBuf
    KPipeWireRecord
    PkgConfig::OPENSSL_CRYPTO
    PkgConfig::LIBPULSE
    PkgConfig::XKBCOMMON
)

target_compile_options(wayrdp_core PRIVATE -Wall -Wextra -Wpedantic)

if(HAVE_LIBEI_TEXT)
    target_compile_definitions(wayrdp_core PUBLIC HAVE_LIBEI_TEXT)
endif()

if(HAVE_LIBEI_DISCONNECT)
    target_compile_definitions(wayrdp_core PUBLIC HAVE_LIBEI_DISCONNECT)
endif()

if(HAVE_KPIPEWIRE_COLOR_RANGE)
    target_compile_definitions(wayrdp_core PUBLIC HAVE_KPIPEWIRE_COLOR_RANGE)
endif()

add_executable(wayrdp
    src/core/main.cpp
    src/video/CodecHooks.cpp
)
set_target_properties(wayrdp PROPERTIES ENABLE_EXPORTS ON)
target_compile_options(wayrdp PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(wayrdp PRIVATE
    wayrdp_core
    PkgConfig::LIBAV
)

install(TARGETS wayrdp DESTINATION bin)

if(BUILD_TESTING)
    add_executable(test_wayrdp tests/test_wayrdp.cpp)
    target_compile_options(test_wayrdp PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(test_wayrdp PRIVATE
        wayrdp_core
        Qt6::Test
    )
    add_test(NAME wayrdp_unit_tests COMMAND test_wayrdp)
    set_tests_properties(wayrdp_unit_tests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()
