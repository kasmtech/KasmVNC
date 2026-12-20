# x64-windows with release-only dependencies. The server ships RelWithDebInfo,
# so the debug half of every vcpkg port is never linked; skipping it roughly
# halves cold dependency builds (CI runners have 2 vCPUs and a 2 h limit).
# Release ports still install their PDBs for crash symbolization.
set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE dynamic)
set(VCPKG_BUILD_TYPE release)
