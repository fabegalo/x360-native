# x360n supervisor. Uses SDK headers (XEX structures from rex/system/util/xex2_info.h,
# CLI11) and fmt; does not link the ReXGlue runtime.
add_library(x360n_core STATIC
    sha256.cpp
    digest_batch.cpp
    preparation.cpp
    xex_identity.cpp
    paths.cpp
    host_platform.cpp
    aot_pipeline.cpp
    report.cpp
    session_profile.cpp
    renderer_settings.cpp
    console_settings.cpp
    license_settings.cpp
    session_window.cpp
    workspace_lease.cpp
)
target_include_directories(x360n_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(x360n_core SYSTEM PRIVATE ${X360_REXGLUE_DIR}/thirdparty/inja/third_party/include)
target_include_directories(x360n_core SYSTEM PUBLIC
    ${X360_REXGLUE_DIR}/include
    ${X360_REXGLUE_DIR}/thirdparty/cli11/include)
target_link_libraries(x360n_core PUBLIC x360n_process PRIVATE tomlplusplus)
if(WIN32)
    # dbghelp: stack walk of a crashed child (x360n run --crash-stack); part of Windows.
    target_link_libraries(x360n_core PUBLIC dbghelp user32 gdi32 bcrypt)
endif()
target_compile_options(x360n_core PUBLIC -Wall -Wextra)

# Verification streams thousands of files even in the local Debug frontend.
# Keep assertions, debug CRT and symbols, but optimize these CPU hot loops.
# Title/SDK presets and every other supervisor source retain their flags.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    set_source_files_properties(digest_batch.cpp preparation.cpp PROPERTIES
        COMPILE_OPTIONS "$<$<CONFIG:Debug>:-O2>")
endif()
target_compile_definitions(x360n_core PUBLIC
    X360N_VERSION="${X360N_VERSION}"
    X360N_BUILD_CONFIG="$<CONFIG>"
    X360N_SDK_COMMIT_LOCKED="${X360_SDK_COMMIT_LOCKED}"
    X360N_SDK_TAG_LOCKED="${X360_SDK_TAG_LOCKED}"
    X360N_LLVM_VERSION_LOCKED="${X360_LLVM_VERSION_LOCKED}")

add_executable(x360n main.cpp)
target_link_libraries(x360n PRIVATE x360n_core)
# UTF-8 process code page (Windows 10 1903+), as the titles: narrow paths and
# messages carry any Unicode folder name without changing the system locale.
if(WIN32)
  target_link_options(x360n PRIVATE "LINKER:/MANIFESTINPUT:${PROJECT_SOURCE_DIR}/cmake/runtime/x360n_runtime.manifest")
  set_property(TARGET x360n APPEND PROPERTY LINK_DEPENDS "${PROJECT_SOURCE_DIR}/cmake/runtime/x360n_runtime.manifest")
endif()
