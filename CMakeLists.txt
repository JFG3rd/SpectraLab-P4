cmake_minimum_required(VERSION 3.16.0)

# Add project components directory so pure ESP-IDF cmake builds (idf.py build)
# can find our custom components.  PlatformIO auto-detects components/ at the
# project root, so no extra configuration is needed for PlatformIO builds.
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_SOURCE_DIR}/components")
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_SOURCE_DIR}/src")

# Explicit firmware release version used by esp_app_get_description()->version.
set(PROJECT_VER "1.3.2")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(SpectraLab-P4)

# ── esp_ipa: strip the stale dummy sensor-tuning object ──────────────────────
#
# espressif__esp_ipa's prebuilt lib/<target>/<idf>/libesp_ipa.a ships an
# esp_video_ipa_config.c.obj built from Espressif's own `test_apps_dummy` JSON.
# It defines the same esp_ipa_pipeline_get_config() as the config generated
# from the real sensor JSONs, and the component's CMakeLists deliberately
# creates a circular link (`target_link_libraries(prebuilt INTERFACE
# ${COMPONENT_LIB})`) so the archives repeat on the link line — which lets the
# prebuilt's copy win. The lookup then returns NULL for every sensor,
# esp_video logs "failed to get configuration to initialize ISP controller",
# white-balance gains are never set and VIDIOC_STREAMON fails.
#
# This MUST run here rather than from tools/generate_esp_ipa_config.py: the
# component manager repopulates managed_components/ during project(), which
# undoes any strip done earlier at PlatformIO script-parse time. Running after
# project() puts it after the restore and before the link.
#
# Idempotent — on later configures the member is already gone.
# The archive name varies by esp_ipa release and silicon/libc variant
# (libesp_ipa.a, libesp_ipa_p4_less_v3.a, libesp_ipa_p4_less_v3_newlib.a, ...);
# esp_ipa 2.5.0 moved the dummy into the variant archives, and a glob that
# only matched libesp_ipa.a silently stopped stripping anything.
file(GLOB _ipa_prebuilt_libs
     "${CMAKE_SOURCE_DIR}/managed_components/espressif__esp_ipa/lib/*/*/libesp_ipa*.a")
foreach(_ipa_lib ${_ipa_prebuilt_libs})
    execute_process(COMMAND "${CMAKE_AR}" t "${_ipa_lib}"
                    OUTPUT_VARIABLE _ipa_members ERROR_QUIET)
    if(_ipa_members MATCHES "esp_video_ipa_config\\.c\\.obj")
        execute_process(COMMAND "${CMAKE_AR}" d "${_ipa_lib}" esp_video_ipa_config.c.obj)
        message(STATUS "esp_ipa: stripped stale esp_video_ipa_config.c.obj from ${_ipa_lib}")
    endif()
endforeach()

# ── esp_hosted: keep its forced include on esp_hosted's own sources ─────────
#
# esp_hosted >= 3.0 force-includes eh_host_port_master_config.h into every
# host-side source via an INTERFACE compile option on eh_host_config,
# "SHELL:-include eh_host_port_master_config.h". Through esp_hosted's INTERFACE
# libraries that option propagates to every consumer, the app included, and
# PlatformIO's espidf builder (pioarduino 61.04.00) then breaks it twice:
#   1. get_app_flags() sorts the app's flags alphabetically, tearing
#      "-include" from its file name: GCC reads the header as a second input
#      ("cannot specify '-o' with '-c' ... with multiple files");
#   2. it merges the app's flags into the GLOBAL environment, so the header
#      reaches every component and the bootloader, where esp_hosted's Kconfig
#      is absent and the header hits its own "No Slave Target" #error.
#
# So: drop the option from eh_host_config's interface, and add it instead as a
# PRIVATE option on every compiled target defined under the esp_hosted
# component directory, in GCC's joined form -include<abs path>, which is a
# single token and needs no include path. Runs after project(), before CMake
# generates the code model PlatformIO reads. A post: SCons script cannot do
# this: the builder clones per-component environments before it runs.
# Re-check on every platform/esp_hosted bump; delete once the builder stops
# sorting and globally merging app flags.
function(_spectralab_collect_targets dir out_var)
    get_property(_targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
    get_property(_subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    foreach(_sub IN LISTS _subdirs)
        _spectralab_collect_targets("${_sub}" _sub_targets)
        list(APPEND _targets ${_sub_targets})
    endforeach()
    set(${out_var} "${_targets}" PARENT_SCOPE)
endfunction()

if(TARGET eh_host_config)
    get_target_property(_eh_opts eh_host_config INTERFACE_COMPILE_OPTIONS)
    get_target_property(_eh_incs eh_host_config INTERFACE_INCLUDE_DIRECTORIES)
    find_file(_eh_hdr eh_host_port_master_config.h PATHS ${_eh_incs} NO_DEFAULT_PATH)
    if(_eh_opts AND _eh_hdr)
        list(FILTER _eh_opts EXCLUDE REGEX "^SHELL:-include[ \t]")
        set_target_properties(eh_host_config PROPERTIES INTERFACE_COMPILE_OPTIONS "${_eh_opts}")

        idf_component_get_property(_eh_dir espressif__esp_hosted COMPONENT_DIR)
        _spectralab_collect_targets("${_eh_dir}" _eh_targets)
        set(_eh_n 0)
        foreach(_t IN LISTS _eh_targets)
            get_target_property(_type ${_t} TYPE)
            if(_type MATCHES "^(STATIC_LIBRARY|OBJECT_LIBRARY|SHARED_LIBRARY|MODULE_LIBRARY)$")
                target_compile_options(${_t} PRIVATE "-include${_eh_hdr}")
                math(EXPR _eh_n "${_eh_n} + 1")
            endif()
        endforeach()
        message(STATUS "esp_hosted: forced include moved to ${_eh_n} own targets")
    endif()
endif()
