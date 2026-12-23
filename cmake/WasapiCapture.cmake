# Patch a build-local copy of the pinned JUCE module, never the user's SDK.
get_target_property(device_sources juce_audio_devices INTERFACE_SOURCES)
set(device_module "")
foreach(source IN LISTS device_sources)
  if(source MATCHES "/juce_audio_devices[.]cpp$")
    get_filename_component(device_module "${source}" DIRECTORY)
    set(original_cpp "${source}")
    break()
  endif()
endforeach()
if(NOT device_module)
  message(FATAL_ERROR "Could not locate the JUCE audio devices implementation")
endif()
set(overlay "${CMAKE_CURRENT_BINARY_DIR}/livehost-wasapi/juce_audio_devices")
file(MAKE_DIRECTORY "${overlay}")
file(COPY "${device_module}/" DESTINATION "${overlay}")
# COPY may keep a previously patched file; refresh the patch target explicitly.
configure_file("${device_module}/native/juce_WASAPI_windows.cpp"
               "${overlay}/native/juce_WASAPI_windows.cpp" COPYONLY)
find_package(Git REQUIRED)
set(patch "${CMAKE_CURRENT_LIST_DIR}/wasapi-exclusive-capture.patch")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${patch}")
execute_process(COMMAND "${CMAKE_COMMAND}" -E env "GIT_CEILING_DIRECTORIES=${CMAKE_CURRENT_BINARY_DIR}/livehost-wasapi"
                "${GIT_EXECUTABLE}" apply --no-index --whitespace=nowarn "${patch}"
                WORKING_DIRECTORY "${overlay}" COMMAND_ERROR_IS_FATAL ANY)
list(REMOVE_ITEM device_sources "${original_cpp}")
list(APPEND device_sources "${overlay}/juce_audio_devices.cpp")
set_property(TARGET juce_audio_devices PROPERTY INTERFACE_SOURCES "${device_sources}")
