cmake_minimum_required(VERSION 3.21)

project(obs-ffgl VERSION 0.1.2 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_package(Threads REQUIRED)

# --- third-party header trees -------------------------------------------------
#
# Fetched by scripts/bootstrap.sh rather than vendored or submoduled; the
# reasoning is in that script. Failing loudly here is much kinder than three
# hundred lines of "no such file: obs-module.h".
set(OBS_TREE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/obs-studio)
set(SIMDE_TREE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/simde)
set(OBS_GENERATED ${CMAKE_CURRENT_SOURCE_DIR}/third_party/obs-generated)
set(OXBOW ${CMAKE_CURRENT_SOURCE_DIR}/third_party/oxbow)

if(APPLE AND NOT EXISTS ${OBS_TREE}/libobs/obs-module.h)
  message(FATAL_ERROR "libobs headers missing. Run ./scripts/bootstrap.sh first.")
endif()
if(NOT EXISTS ${OXBOW}/src/ffgl/ffgl_host.h)
  message(FATAL_ERROR "oxbow submodule missing. Run:\n"
                      "  git submodule update --init --recursive")
endif()
if(NOT EXISTS ${OXBOW}/third_party/ffgl/source/lib/ffgl/FFGL.h)
  message(FATAL_ERROR "The FFGL SDK is a submodule *of oxbow*. Run:\n"
                      "  git submodule update --init --recursive")
endif()

# Keep upstream sources pinned. Apply our small FFGL ABI extension to a
# generated copy; no unpublishable gitlink or independent host implementation.
find_program(PATCH_EXECUTABLE patch REQUIRED)
set(OXBOW_HOST ${CMAKE_CURRENT_BINARY_DIR}/oxbow-host)
file(MAKE_DIRECTORY "${OXBOW_HOST}/ffgl")
foreach(file ffgl_host.h ffgl_host.cpp)
  configure_file("${OXBOW}/src/ffgl/${file}" "${OXBOW_HOST}/ffgl/${file}" COPYONLY)
endforeach()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/patches/oxbow-fft-buffer.patch")
execute_process(COMMAND "${PATCH_EXECUTABLE}" -p1 -i "${CMAKE_CURRENT_SOURCE_DIR}/patches/oxbow-fft-buffer.patch"
  WORKING_DIRECTORY "${OXBOW_HOST}" COMMAND_ERROR_IS_FATAL ANY)

# --- the module ---------------------------------------------------------------
#
# MODULE, not SHARED: on macOS this has to be a loadable bundle for dlopen, and
# on every platform OBS loads it rather than links it.
add_library(obs-ffgl MODULE
  src/module.cpp
  src/ffgl_catalog.cpp
  src/ffgl_effect.cpp
  src/gl_state_guard.cpp
  src/audio_spectrum.cpp

  # oxbow's FFGL host, compiled from the submodule rather than copied. It is
  # the canonical implementation; the fleet has been bitten before by a second
  # copy quietly becoming the real one.
  ${OXBOW_HOST}/ffgl/ffgl_host.cpp
  ${OXBOW}/src/core/dylib.cpp
)

target_link_libraries(obs-ffgl PRIVATE Threads::Threads)

target_include_directories(obs-ffgl PRIVATE
  src
  ${OXBOW_HOST}
  ${OXBOW}/src
  ${OXBOW}/third_party/ffgl/source/lib
)

set_target_properties(obs-ffgl PROPERTIES
  PREFIX ""
  OUTPUT_NAME "obs-ffgl"
)

if(APPLE)
  target_include_directories(obs-ffgl PRIVATE ${OBS_TREE}/libobs ${OBS_GENERATED} ${SIMDE_TREE})
  # Link straight against the libobs inside the user's own OBS.app. Its install
  # name is @rpath/libobs.framework/Versions/A/libobs, and OBS's *executable*
  # carries the matching @executable_path/../Frameworks rpath — so the plugin
  # needs no rpath of its own, exactly like the shipping third-party plugins.
  set(OBS_APP "/Applications/OBS.app" CACHE PATH "OBS.app to link libobs from")
  set(LIBOBS ${OBS_APP}/Contents/Frameworks/libobs.framework/Versions/A/libobs)
  if(NOT EXISTS ${LIBOBS})
    message(FATAL_ERROR "No libobs at ${LIBOBS}. Set -DOBS_APP=/path/to/OBS.app")
  endif()

  target_compile_definitions(obs-ffgl PRIVATE GL_SILENCE_DEPRECATION)
  target_link_libraries(obs-ffgl PRIVATE ${LIBOBS} "-framework OpenGL")

  # OBS resolves a module's data (locale, and anything obs_module_file asks
  # for) to Contents/Resources inside the bundle. MACOSX_PACKAGE_LOCATION puts
  # them there as part of the build, so the built bundle is already complete
  # and `cmake --install` has nothing extra to do.
  file(GLOB_RECURSE OBS_FFGL_LOCALE ${CMAKE_CURRENT_SOURCE_DIR}/data/locale/*.ini)
  target_sources(obs-ffgl PRIVATE ${OBS_FFGL_LOCALE})
  set_source_files_properties(${OBS_FFGL_LOCALE} PROPERTIES
    MACOSX_PACKAGE_LOCATION "Resources/locale")

  set_target_properties(obs-ffgl PROPERTIES
    BUNDLE TRUE
    BUNDLE_EXTENSION "plugin"
    MACOSX_BUNDLE_BUNDLE_NAME "obs-ffgl"
    MACOSX_BUNDLE_GUI_IDENTIFIER "com.stoatworks.obs-ffgl"
    MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
    MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
  )
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  find_package(libobs CONFIG REQUIRED)
  find_package(OpenGL REQUIRED)
  find_package(GLEW REQUIRED)
  target_link_libraries(obs-ffgl PRIVATE OBS::libobs OpenGL::GL GLEW::GLEW ${CMAKE_DL_LIBS})
else()
  message(FATAL_ERROR "Unsupported host platform")
endif()

# --- install ------------------------------------------------------------------
#
# OBS scans this directory on start-up. There is no packaging step: copy the
# bundle in and restart OBS.
if(APPLE)
  set(OBS_PLUGIN_DIR "$ENV{HOME}/Library/Application Support/obs-studio/plugins")
  # A MODULE target needs LIBRARY DESTINATION even when BUNDLE is set — CMake
  # refuses to configure without it, and then only uses BUNDLE.
  install(TARGETS obs-ffgl
          BUNDLE DESTINATION "${OBS_PLUGIN_DIR}"
          LIBRARY DESTINATION "${OBS_PLUGIN_DIR}")
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  install(TARGETS obs-ffgl LIBRARY DESTINATION bin/64bit)
  install(DIRECTORY data/ DESTINATION data)
  install(FILES LICENSE ATTRIBUTIONS.md COPYING-GPL-2.0 DESTINATION .)
  install(FILES "${OXBOW}/LICENSE" DESTINATION . RENAME LICENSE-oxbow)
  install(FILES "${OXBOW}/third_party/ffgl/LICENSE.md" DESTINATION . RENAME LICENSE-ffgl-sdk.md)
endif()

# Opt-in, real SDK fixtures. Not installed with the module.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  option(OBS_FFGL_LINUX_TESTS "Build Linux FFGL pixel qualification" OFF)
  if(OBS_FFGL_LINUX_TESTS)
    set(FFGL_SDK ${OXBOW}/third_party/ffgl/source)
    add_library(ffgl-test-sdk STATIC ${FFGL_SDK}/lib/FFGLSDK.cpp)
    set_target_properties(ffgl-test-sdk PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_include_directories(ffgl-test-sdk PUBLIC ${FFGL_SDK}/lib)
    target_link_libraries(ffgl-test-sdk PUBLIC GLEW::GLEW OpenGL::GL)
    target_compile_definitions(ffgl-test-sdk PRIVATE NDEBUG)
    add_library(Gradients MODULE ${FFGL_SDK}/plugins/Gradients/FFGLGradients.cpp)
    add_library(AddSubtract MODULE ${FFGL_SDK}/plugins/AddSubtract/AddSubtract.cpp)
    foreach(guest Gradients AddSubtract)
      target_link_libraries(${guest} PRIVATE ffgl-test-sdk)
      target_compile_definitions(${guest} PRIVATE NDEBUG)
      set_target_properties(${guest} PROPERTIES PREFIX "" LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/guests")
    endforeach()
    add_library(SlowAddSubtract MODULE ${FFGL_SDK}/plugins/AddSubtract/AddSubtract.cpp tools/slow_guest.cpp)
    target_link_libraries(SlowAddSubtract PRIVATE ffgl-test-sdk)
    target_compile_definitions(SlowAddSubtract PRIVATE NDEBUG)
    set_target_properties(SlowAddSubtract PROPERTIES PREFIX "" LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/slow")
    add_executable(ffgl-linux-probe tools/linux_probe.cpp src/gl_state_guard.cpp)
    target_include_directories(ffgl-linux-probe PRIVATE src ${OXBOW}/src)
    target_link_libraries(ffgl-linux-probe PRIVATE OBS::libobs GLEW::GLEW OpenGL::GL)
    enable_testing()
    find_program(XVFB_RUN xvfb-run REQUIRED)
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test-home")
    add_test(NAME ffgl-linux-pixels COMMAND ${CMAKE_COMMAND} -E env
      "HOME=${CMAKE_CURRENT_BINARY_DIR}/test-home"
      "XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/test-home"
      "OBS_FFGL_PATH=$<TARGET_FILE_DIR:Gradients>"
      "OBS_FFGL_SLOW_FIXTURE=$<TARGET_FILE:SlowAddSubtract>"
      "LIBGL_ALWAYS_SOFTWARE=1"
      ${XVFB_RUN} -a $<TARGET_FILE:ffgl-linux-probe>
      $<TARGET_FILE:obs-ffgl> "${CMAKE_CURRENT_SOURCE_DIR}/data"
      $<TARGET_FILE:Gradients> $<TARGET_FILE:AddSubtract>)
    set_tests_properties(ffgl-linux-pixels PROPERTIES TIMEOUT 30)
    set(OBS_FFGL_MACROBLOCK_FIXTURE "" CACHE FILEPATH "Optional independently built Macroblock FFGL module")
    if(OBS_FFGL_MACROBLOCK_FIXTURE)
      if(NOT EXISTS "${OBS_FFGL_MACROBLOCK_FIXTURE}")
        message(FATAL_ERROR "Macroblock fixture does not exist: ${OBS_FFGL_MACROBLOCK_FIXTURE}")
      endif()
      get_filename_component(MACROBLOCK_DIR "${OBS_FFGL_MACROBLOCK_FIXTURE}" DIRECTORY)
      add_test(NAME ffgl-linux-macroblock-audio COMMAND ${CMAKE_COMMAND} -E env
        "HOME=${CMAKE_CURRENT_BINARY_DIR}/test-home"
        "XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/test-home"
        "OBS_FFGL_PATH=$<TARGET_FILE_DIR:Gradients>:${MACROBLOCK_DIR}"
        "OBS_FFGL_SLOW_FIXTURE=$<TARGET_FILE:SlowAddSubtract>"
        "LIBGL_ALWAYS_SOFTWARE=1"
        ${XVFB_RUN} -a $<TARGET_FILE:ffgl-linux-probe>
        $<TARGET_FILE:obs-ffgl> "${CMAKE_CURRENT_SOURCE_DIR}/data"
        $<TARGET_FILE:Gradients> $<TARGET_FILE:AddSubtract>
        "${OBS_FFGL_MACROBLOCK_FIXTURE}")
      set_tests_properties(ffgl-linux-macroblock-audio PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
      add_test(NAME ffgl-linux-benchmark-smoke COMMAND ${CMAKE_COMMAND} -E env
        "HOME=${CMAKE_CURRENT_BINARY_DIR}/test-home"
        "XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/test-home"
        "OBS_FFGL_PATH=$<TARGET_FILE_DIR:Gradients>:${MACROBLOCK_DIR}"
        "OBS_FFGL_BENCH=smoke"
        "LIBGL_ALWAYS_SOFTWARE=1"
        ${XVFB_RUN} -a $<TARGET_FILE:ffgl-linux-probe>
        $<TARGET_FILE:obs-ffgl> "${CMAKE_CURRENT_SOURCE_DIR}/data"
        $<TARGET_FILE:Gradients> $<TARGET_FILE:AddSubtract>
        "${OBS_FFGL_MACROBLOCK_FIXTURE}")
      set_tests_properties(ffgl-linux-benchmark-smoke PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)

    endif()
  endif()
endif()
