add_executable(qdloader_wtp_test wtp_test.c)
add_executable(qdloader_exit_test exit_test.c ../upgrade.c)
target_link_options(qdloader_exit_test PRIVATE -Wl,--wrap=open)
target_compile_definitions(qdloader_exit_test PRIVATE
    clock_gettime=mock_clock_gettime
    usleep=mock_usleep
    close=mock_close
    flock=mock_flock
)

foreach(target qdloader_wtp_test qdloader_exit_test)
    set_target_properties(${target} PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
    target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/..")
    target_compile_definitions(${target} PRIVATE _DEFAULT_SOURCE)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Werror -UNDEBUG)
endforeach()

foreach(test
    normal ready-first disconnect-loss rom-normal
    rom-lapw rom-lapw-invalid rom-unknown-processor
    error-handshake error-first error-later error-length
    short-header truncated-payload verify-nack
    rom-nack rom-wrong-command fast-nack
    busy-timeout pending-timeout inflight-timeout
    preamble-unanswered preamble-no-handshake
    repeat-tim repeat-fbf rom-repeat-tim rom-repeat-dkb
    reverse-order rom-reverse-order
)
    add_test(NAME qdloader.wtp.${test} COMMAND qdloader_wtp_test ${test})
    set_tests_properties(qdloader.wtp.${test} PROPERTIES TIMEOUT 10)
endforeach()

foreach(test
    success usage invalid-image open-failed early-io
    flash-timeout flash-error flash-io
    usb-not-recovered wrong-version close-after-flash no-target
)
    add_test(NAME qdloader.exit.${test} COMMAND qdloader_exit_test ${test})
    set_tests_properties(qdloader.exit.${test} PROPERTIES TIMEOUT 10)
endforeach()

