# The launcher (Windows): control mapping, settings, and starting the game.
if(WIN32)
  add_executable(nsmbw-launcher WIN32 launcher.cpp ../runtime/input/input.cpp)
  target_include_directories(nsmbw-launcher PRIVATE ../runtime/input)
  target_link_libraries(nsmbw-launcher PRIVATE shell32 ole32)
  # Next to nsmbw.exe, which it starts.
  set_target_properties(nsmbw-launcher PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/runtime")
endif()
