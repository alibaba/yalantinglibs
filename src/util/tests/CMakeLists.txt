set(CMAKE_INCLUDE_CURRENT_DIR ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/output/tests/util)

add_executable(util_meta_string_test test_meta_string.cpp)
add_executable(util_time_test test_time_util.cpp)
add_executable(util_concurrentqueue_test main.cpp test_concurrentqueue.cpp)

add_test(NAME util_meta_string_test COMMAND util_meta_string_test)
add_test(NAME util_time_test COMMAND util_time_test)
add_test(NAME util_concurrentqueue_test COMMAND util_concurrentqueue_test)
set_tests_properties(util_concurrentqueue_test PROPERTIES TIMEOUT 30)
