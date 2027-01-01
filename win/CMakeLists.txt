include_directories(${CMAKE_SOURCE_DIR}/common ${CMAKE_SOURCE_DIR}/win)

configure_file(resdefs.h.in ${CMAKE_CURRENT_BINARY_DIR}/resdefs.h)

IF(CMAKE_BUILD_TYPE MATCHES Debug)
  add_definitions(-D_DEBUG)
ENDIF()

# --- Version resources --------------------------------------------------------
# CI passes the product version (.ci/windows-build.ps1, the same one the MSI
# gets) and the commit. A local build stays 0.0.0.0, which marks it as a
# development build; .ci/windows-msi.ps1 then picks the version from git.
set(KASMVNC_WIN_VERSION "0.0.0.0" CACHE STRING
    "Version of the Windows programs: major.minor.patch.build")
set(KASMVNC_WIN_COMMIT "" CACHE STRING "Commit the Windows programs are built from")
if(NOT KASMVNC_WIN_VERSION MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)\\.([0-9]+)$")
  message(FATAL_ERROR "KASMVNC_WIN_VERSION must be major.minor.patch.build, got '${KASMVNC_WIN_VERSION}'")
endif()
foreach(field 1 2 3 4)
  if(CMAKE_MATCH_${field} GREATER 65535)
    message(FATAL_ERROR "KASMVNC_WIN_VERSION field ${CMAKE_MATCH_${field}} exceeds 65535")
  endif()
endforeach()
string(REPLACE "." "," KASM_RC_VERSION "${KASMVNC_WIN_VERSION}")
set(KASM_RC_PRODUCT_VERSION "${KASMVNC_WIN_VERSION}")
if(KASMVNC_WIN_COMMIT)
  if(NOT KASMVNC_WIN_COMMIT MATCHES "^[0-9a-fA-F]+$")
    message(FATAL_ERROR "KASMVNC_WIN_COMMIT must be a commit hash, got '${KASMVNC_WIN_COMMIT}'")
  endif()
  string(APPEND KASM_RC_PRODUCT_VERSION " (${KASMVNC_WIN_COMMIT})")
endif()
if(KASMVNC_WIN_VERSION STREQUAL "0.0.0.0")
  string(APPEND KASM_RC_PRODUCT_VERSION " development build")
  set(KASM_RC_FLAGS "VS_FF_PRERELEASE")
else()
  set(KASM_RC_FLAGS "0x0L")
endif()
message(STATUS "Windows programs version: ${KASM_RC_PRODUCT_VERSION}")

# Adds a VERSIONINFO resource to target. filename is the built file's name.
function(kasm_win_version_resource target filename description)
  set(KASM_RC_FILENAME "${filename}")
  get_filename_component(KASM_RC_NAME "${filename}" NAME_WE)
  set(KASM_RC_DESCRIPTION "${description}")
  get_target_property(type ${target} TYPE)
  if(type STREQUAL "SHARED_LIBRARY")
    set(KASM_RC_FILETYPE "VFT_DLL")
  else()
    set(KASM_RC_FILETYPE "VFT_APP")
  endif()
  set(rc ${CMAKE_CURRENT_BINARY_DIR}/version-${target}.rc)
  configure_file(${CMAKE_SOURCE_DIR}/win/version.rc.in ${rc} @ONLY)
  target_sources(${target} PRIVATE ${rc})
endfunction()

# --- KasmVNC server for the interactive Windows desktop --------------------

# Event Log manifest -> EventWrite macros (KasmVNCEvents.h) and the message
# and template resources embedded in the exe. The manifest itself is
# installed next to the exe for wevtutil im (kasmvncserver -InstallService).
find_program(KASM_MC_EXECUTABLE mc
  HINTS "$ENV{WindowsSdkVerBinPath}/x64" "$ENV{WindowsSdkBinPath}/x64")
if(NOT KASM_MC_EXECUTABLE)
  message(FATAL_ERROR "mc.exe (Windows SDK message compiler) not found; "
                      "build from a Visual Studio developer prompt")
endif()
set(KASM_EVENTS_MAN ${CMAKE_CURRENT_SOURCE_DIR}/kasmvncserver/events/kasmvnc-events.man)
set(KASM_EVENTS_DIR ${CMAKE_CURRENT_BINARY_DIR}/events)
add_custom_command(
  OUTPUT ${KASM_EVENTS_DIR}/KasmVNCEvents.h ${KASM_EVENTS_DIR}/KasmVNCEvents.rc
         ${KASM_EVENTS_DIR}/KasmVNCEventsTEMP.BIN ${KASM_EVENTS_DIR}/KasmVNCEvents_MSG00001.bin
  COMMAND ${CMAKE_COMMAND} -E make_directory ${KASM_EVENTS_DIR}
  COMMAND ${KASM_MC_EXECUTABLE} -um -h ${KASM_EVENTS_DIR} -r ${KASM_EVENTS_DIR}
          -z KasmVNCEvents ${KASM_EVENTS_MAN}
  DEPENDS ${KASM_EVENTS_MAN}
  COMMENT "Compiling the KasmVNC event manifest"
  VERBATIM)

add_executable(kasmvncserver
  ${KASM_EVENTS_DIR}/KasmVNCEvents.h
  ${KASM_EVENTS_DIR}/KasmVNCEvents.rc
  kasmvncserver/EventLog.cxx
  kasmvncserver/Policy.cxx
  kasmvncserver/PolicyRegistry.cxx
  kasmvncserver/main.cxx
  kasmvncserver/WinDesktop.cxx
  kasmvncserver/DxgiCapture.cxx
  kasmvncserver/VirtualDisplay.cxx
  kasmvncserver/WinInput.cxx
  kasmvncserver/WinClipboard.cxx
  kasmvncserver/CrashHandler.cxx
  kasmvncserver/InputDesktop.cxx
  kasmvncserver/Service.cxx
  kasmvncserver/SsoBroker.cxx
  kasmvncserver/Setup.cxx
  # kasmvnc.yaml handling shared with the native Linux launcher
  ${CMAKE_SOURCE_DIR}/unix/vncserver-native/config.cxx)

target_include_directories(kasmvncserver PRIVATE ${CMAKE_SOURCE_DIR}/win/kasmvncserver
  ${CMAKE_SOURCE_DIR}/win/credprov ${KASM_EVENTS_DIR})
target_link_libraries(kasmvncserver
  rfb network rdr os
  yaml
  PNG::PNG
  OpenSSL::SSL OpenSSL::Crypto
  d3d11 dxgi user32 gdi32 advapi32 shcore psapi ws2_32 iphlpapi dbghelp
  cfgmgr32 swdevice userenv wtsapi32 crypt32 setupapi newdev netapi32)
kasm_win_version_resource(kasmvncserver kasmvncserver.exe "KasmVNC Server")
target_compile_definitions(kasmvncserver PRIVATE
  KASMVNC_WIN_VERSION_STRING="${KASM_RC_PRODUCT_VERSION}")

# Credential provider for single sign-on into the console (SsoMode).
add_subdirectory(credprov)

# --- Password tool -----------------------------------------------------------

add_executable(kasmvncpasswd
  ${CMAKE_SOURCE_DIR}/unix/kasmvncpasswd/kasmvncpasswd.c
  ${CMAKE_SOURCE_DIR}/unix/kasmvncpasswd/kasmpasswd.c)
target_link_libraries(kasmvncpasswd kasm_win32_compat OpenSSL::Crypto)
kasm_win_version_resource(kasmvncpasswd kasmvncpasswd.exe "KasmVNC password tool")

# Ship the vcpkg DLLs the build copied next to the programs (applocal).
# credprov is the credential provider's own build folder: its DLL is
# installed once, at the top level, by win/credprov/CMakeLists.txt.
install(DIRECTORY $<TARGET_FILE_DIR:kasmvncserver>/ DESTINATION .
        FILES_MATCHING PATTERN "*.dll" PATTERN "CMakeFiles" EXCLUDE PATTERN "events" EXCLUDE
        PATTERN "credprov" EXCLUDE)
install(TARGETS kasmvncserver kasmvncpasswd RUNTIME DESTINATION .)
install(FILES
  ${CMAKE_SOURCE_DIR}/unix/kasmvnc_defaults.yaml
  ${CMAKE_SOURCE_DIR}/win/kasmvnc_windows.yaml
  ${KASM_EVENTS_MAN}
  DESTINATION .)

# Licences of the vcpkg dependencies whose DLLs ship next to the programs,
# one folder per port (licenses\<port>\copyright). vcpkg's own helper
# ports build nothing that ships.
if(DEFINED VCPKG_INSTALLED_DIR AND DEFINED VCPKG_TARGET_TRIPLET)
  set(KASM_VCPKG_SHARE ${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/share)
  file(GLOB KASM_LICENSES RELATIVE ${KASM_VCPKG_SHARE} ${KASM_VCPKG_SHARE}/*/copyright)
  foreach(license ${KASM_LICENSES})
    get_filename_component(port ${license} DIRECTORY)
    if(NOT port MATCHES "^vcpkg-")
      install(FILES ${KASM_VCPKG_SHARE}/${license} DESTINATION licenses/${port})
    endif()
  endforeach()
endif()

# Group Policy templates: copy to PolicyDefinitions (or the central store),
# or import into Intune. See win/docs/group-policy.md.
install(DIRECTORY ${CMAKE_SOURCE_DIR}/win/admx/ DESTINATION policy
  PATTERN "policy-coverage.yaml" EXCLUDE)  # review record, not a template

# The web client, built from the kasmweb submodule (npm run build).
set(KASMVNC_WWW_DIR "${CMAKE_SOURCE_DIR}/kasmweb/dist" CACHE PATH
    "Built web client to install as www")
if(EXISTS "${KASMVNC_WWW_DIR}/index.html")
  install(DIRECTORY "${KASMVNC_WWW_DIR}/" DESTINATION www)
else()
  message(WARNING "No built web client in ${KASMVNC_WWW_DIR}; set KASMVNC_WWW_DIR to install one")
endif()

# --- TigerVNC-era Windows server (winvnc4) -----------------------------------
# Unmaintained: GDI polling, no web client support. Kept buildable on request
# only; kasmvncserver above replaces it.

option(BUILD_WINVNC "Build the legacy TigerVNC winvnc4 server" OFF)
if(BUILD_WINVNC)
  add_subdirectory(rfb_win32)
  add_subdirectory(winvnc)
  add_subdirectory(vncconfig)
  add_subdirectory(wm_hooks)
endif()
