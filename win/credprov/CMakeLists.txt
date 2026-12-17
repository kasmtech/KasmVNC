# KasmVNC credential provider, loaded by LogonUI (see
# KasmVNCCredentialProvider.cpp). Static C runtime: LogonUI loads the DLL
# with System32's search path, so app-local CRT DLLs are not found. The
# project predates CMP0091, so the runtime flag is swapped here, in this
# directory's scope only.
foreach(flags CMAKE_CXX_FLAGS CMAKE_CXX_FLAGS_DEBUG CMAKE_CXX_FLAGS_RELEASE
              CMAKE_CXX_FLAGS_RELWITHDEBINFO CMAKE_CXX_FLAGS_MINSIZEREL)
  string(REGEX REPLACE "/MD" "/MT" ${flags} "${${flags}}")
endforeach()

add_library(KasmVNCCredentialProvider SHARED
  KasmVNCCredentialProvider.cpp
  KasmVNCCredentialProvider.def)
target_compile_definitions(KasmVNCCredentialProvider PRIVATE UNICODE _UNICODE)
target_link_libraries(KasmVNCCredentialProvider secur32 advapi32 ole32)
set_target_properties(KasmVNCCredentialProvider PROPERTIES PREFIX "")
kasm_win_version_resource(KasmVNCCredentialProvider KasmVNCCredentialProvider.dll
                          "KasmVNC single sign-on credential provider")

install(TARGETS KasmVNCCredentialProvider RUNTIME DESTINATION .)
