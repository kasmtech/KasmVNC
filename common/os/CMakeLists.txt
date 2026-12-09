include_directories(${CMAKE_SOURCE_DIR}/common)

set(OS_SOURCES
  Mutex.cxx
  Thread.cxx
  w32tiger.c
  os.cxx
  CgroupStats.cxx
  CpuStats.cxx)

if(WIN32)
  list(APPEND OS_SOURCES SystemStatsWin.cxx)
else()
  list(APPEND OS_SOURCES SystemStats.cxx)
endif()

add_library(os STATIC ${OS_SOURCES})

if(UNIX)
  target_link_libraries(os pthread)
endif()

if(WIN32)
  target_link_libraries(os psapi)
endif()

if(UNIX)
  libtool_create_control_file(os)
endif()
