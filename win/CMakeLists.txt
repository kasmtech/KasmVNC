include_directories(${CMAKE_SOURCE_DIR}/common ${CMAKE_SOURCE_DIR}/win)

configure_file(resdefs.h.in ${CMAKE_CURRENT_BINARY_DIR}/resdefs.h)

IF(CMAKE_BUILD_TYPE MATCHES Debug)
  add_definitions(-D_DEBUG)
ENDIF()

# --- KasmVNC server for the interactive Windows desktop --------------------

add_executable(kasmvncserver
  kasmvncserver/main.cxx
  kasmvncserver/WinDesktop.cxx
  kasmvncserver/DxgiCapture.cxx
  kasmvncserver/VirtualDisplay.cxx
  kasmvncserver/WinInput.cxx
  kasmvncserver/WinClipboard.cxx
  kasmvncserver/CrashHandler.cxx
  kasmvncserver/InputDesktop.cxx
  kasmvncserver/Service.cxx
  # kasmvnc.yaml handling shared with the native Linux launcher
  ${CMAKE_SOURCE_DIR}/unix/vncserver-native/config.cxx)

target_include_directories(kasmvncserver PRIVATE ${CMAKE_SOURCE_DIR}/win/kasmvncserver)
target_link_libraries(kasmvncserver
  rfb network rdr os
  yaml
  PNG::PNG
  OpenSSL::SSL OpenSSL::Crypto
  d3d11 dxgi user32 gdi32 advapi32 shcore psapi ws2_32 iphlpapi dbghelp
  cfgmgr32 swdevice userenv)

# --- Password tool -----------------------------------------------------------

add_executable(kasmvncpasswd
  ${CMAKE_SOURCE_DIR}/unix/kasmvncpasswd/kasmvncpasswd.c
  ${CMAKE_SOURCE_DIR}/unix/kasmvncpasswd/kasmpasswd.c)
target_link_libraries(kasmvncpasswd kasm_win32_compat OpenSSL::Crypto)

# Ship the vcpkg DLLs the build copied next to the programs (applocal).
install(DIRECTORY $<TARGET_FILE_DIR:kasmvncserver>/ DESTINATION .
        FILES_MATCHING PATTERN "*.dll" PATTERN "CMakeFiles" EXCLUDE)
install(TARGETS kasmvncserver kasmvncpasswd RUNTIME DESTINATION .)
install(FILES
  ${CMAKE_SOURCE_DIR}/unix/kasmvnc_defaults.yaml
  ${CMAKE_SOURCE_DIR}/win/kasmvnc_windows.yaml
  DESTINATION .)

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
