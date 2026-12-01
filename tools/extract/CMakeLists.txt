add_library(nsmbw_disc STATIC src/aes.cpp src/disc.cpp src/keyfind.cpp src/dolphintool.cpp)
target_include_directories(nsmbw_disc PUBLIC src)

add_executable(nsmbw-extract src/main.cpp)
target_link_libraries(nsmbw-extract PRIVATE nsmbw_disc)

if(MSVC)
  target_compile_options(nsmbw_disc PRIVATE /W4)
else()
  target_compile_options(nsmbw_disc PRIVATE -Wall -Wextra)
endif()

enable_testing()
add_executable(aes_test tests/aes_test.cpp)
target_link_libraries(aes_test PRIVATE nsmbw_disc)
add_test(NAME aes_test COMMAND aes_test)

find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  add_test(NAME synthetic_disc_test
           COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/synthetic_disc_test.py
                   $<TARGET_FILE:nsmbw-extract>)
endif()
