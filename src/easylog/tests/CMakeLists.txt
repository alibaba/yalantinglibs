set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/output/tests)
add_executable(easylog_test
        test_easylog.cpp
        main.cpp
        )
add_test(NAME easylog_test COMMAND easylog_test)
set_tests_properties(easylog_test PROPERTIES TIMEOUT 30)

file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/check_exit.cmake" [=[
    if(log_file)
        file(REMOVE "${log_file}")
    endif()
    execute_process(COMMAND "${program}" "${mode}" RESULT_VARIABLE result TIMEOUT 10)
    if(NOT "${result}" STREQUAL "${expected}")
        message(FATAL_ERROR "${mode} returned ${result}, expected ${expected}")
    endif()
    if(log_file)
        file(READ "${log_file}" contents)
        if(NOT contents MATCHES "${marker}")
            message(FATAL_ERROR "Missing '${marker}' in ${log_file}")
        endif()
    endif()
]=])

function(add_easylog_exit_test name mode expected)
    add_test(NAME ${name} COMMAND ${CMAKE_COMMAND}
            "-Dprogram=$<TARGET_FILE:easylog_test>" -Dmode=${mode} -Dexpected=${expected}
            "-Dlog_file=${ARGV3}" "-Dmarker=${ARGV4}"
            -P "${CMAKE_CURRENT_BINARY_DIR}/check_exit.cmake")
    set_tests_properties(${name} PROPERTIES TIMEOUT 15)
endfunction()

add_easylog_exit_test(easylog_critical_exit --critical 1)
add_easylog_exit_test(easylog_appender_exit --appender-exit 42)
add_easylog_exit_test(easylog_appender_exit_deferred --appender-exit-deferred 42)
add_easylog_exit_test(easylog_appender_exit_during_shutdown --appender-exit-during-shutdown 42
        appender_exit.txt "queued before shutdown")
add_easylog_exit_test(easylog_appender_critical_exit --appender-critical 1
        appender_critical.txt "critical exit from appender")
target_compile_definitions(easylog_test PRIVATE STRUCT_PACK_ENABLE_UNPORTABLE_TYPE)

