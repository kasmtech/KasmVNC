set(RFB_WIN32_SOURCES
  AboutDialog.cxx
  Clipboard.cxx
  CurrentUser.cxx
  DeviceContext.cxx
  DeviceFrameBuffer.cxx
  Dialog.cxx
  EventManager.cxx
  LaunchProcess.cxx
  ListViewControl.cxx
  MonitorInfo.cxx
  MsgWindow.cxx
  RegConfig.cxx
  Registry.cxx
  SecurityPage.cxx
  SDisplayCorePolling.cxx
  SDisplayCoreWMHooks.cxx
  SDisplay.cxx
  Security.cxx
  Service.cxx
  SInput.cxx
  SocketManager.cxx
  TCharArray.cxx
  TsSessions.cxx
  Win32Util.cxx
  WMCursor.cxx
  WMHooks.cxx
  WMNotifier.cxx
  WMPoller.cxx
  WMShatter.cxx
  WMWindowCopyRect.cxx)

if (CXX_AVX512_FOUND)
  add_definitions(CXX_AVX512_FLAGS)
  message("-- rfb_win32 AVX512 support enabled")
elseif (CXX_AVX2_FOUND)
  add_definitions(/arch:AVX2)
  message("-- rfb_win32 AVX2 support enabled")
elseif (CXX_AVX_FOUND)
  add_definitions(/arch:AVX)
  message("-- rfb_win32 AVX support enabled")
endif()

if(BUILD_WINVNC)
  set(RFB_WIN32_SOURCES ${RFB_WIN32_SOURCES} CleanDesktop.cxx)
endif()

find_package(DX11 REQUIRED)
include_directories(${DX11_INCLUDE_DIRS})
link_directories(${DX11_LIB_DIRS})

add_library(rfb_win32 STATIC ${RFB_WIN32_SOURCES})

target_link_libraries(rfb_win32 kernel32.lib user32.lib comctl32.lib wtsapi32.lib Shlwapi.lib version.lib)
target_link_libraries(rfb_win32 d3d11.lib)