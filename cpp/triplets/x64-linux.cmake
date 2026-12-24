set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)

set(VCPKG_CMAKE_SYSTEM_NAME Linux)


# onnxruntime (vcpkg port) requires the onnx port to be built with static operator-schema
# registration disabled. With it on, onnx registers its schemas at load time and onnxruntime
# registers them again when a model loads, which printed ~600 "Schema error: Trying to
# register ... already registered" lines to stderr (and tripped an assertion in Debug builds).
# Changing this file changes the ABI hash of every port, so the first configure rebuilds them all.
if(PORT STREQUAL "onnx")
    list(APPEND VCPKG_CMAKE_CONFIGURE_OPTIONS -DONNX_DISABLE_STATIC_REGISTRATION=ON)
endif()
