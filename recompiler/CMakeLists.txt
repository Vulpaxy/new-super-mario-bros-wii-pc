add_executable(nsmbw-recomp src/main.cpp src/dol.cpp src/emit.cpp ${CMAKE_SOURCE_DIR}/runtime/fs/rel.cpp)
target_include_directories(nsmbw-recomp PRIVATE src ${CMAKE_SOURCE_DIR}/runtime/fs)
if(MSVC)
  target_compile_options(nsmbw-recomp PRIVATE /W4)
else()
  target_compile_options(nsmbw-recomp PRIVATE -Wall -Wextra)
endif()

find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND AND NOT MSVC)  # harness build uses GCC/Clang-style flags
  add_test(NAME recomp_exec_test
           COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/recomp_exec_test.py
                   $<TARGET_FILE:nsmbw-recomp> ${CMAKE_SOURCE_DIR}/runtime/cpu ${CMAKE_CXX_COMPILER})
endif()
