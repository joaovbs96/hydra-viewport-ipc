cmake_minimum_required(VERSION 3.20)
project(hydra_viewport_surface CXX)

add_subdirectory(producer)
add_executable(test_producer test/producer/test_producer.cpp)
if(WIN32)
    target_link_libraries(test_producer PRIVATE d3dcompiler)
endif()
add_executable(library_test test/producer/library_test.cpp)
target_include_directories(library_test PRIVATE producer/src)  # the library's own headers
foreach(program test_producer library_test)
    target_link_libraries(${program} PRIVATE hydra_viewport_producer)
    if(MSVC)
        target_compile_options(${program} PRIVATE /W3 /permissive- /EHsc /utf-8)
    else()
        target_compile_options(${program} PRIVATE -Wall -Wextra)
    endif()
endforeach()

# The bytes of the messages and the command line, then the CPU frame transport and the shutdown against a stand-in for the
# main process (CPU pattern, resize, stats, mode, quit, parent death, a shutdown that hangs). No test makes a graphics device.
enable_testing()
add_test(NAME library_test COMMAND library_test)
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    foreach(part transport shutdown)
        add_test(NAME test_producer_${part}
                 COMMAND Python3::Interpreter -I ${CMAKE_CURRENT_SOURCE_DIR}/test/stand_in_main.py $<TARGET_FILE:test_producer> --part ${part})
        set_tests_properties(test_producer_${part} PROPERTIES TIMEOUT 120)
    endforeach()
endif()
