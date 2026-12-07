add_executable(qdloader_wtp_test wtp_test.c)
add_library(qdloader_wtp_fixture OBJECT wtp_test.c)
target_compile_definitions(qdloader_wtp_fixture PRIVATE
    QD_WTP_FIXTURE_ONLY
    mock_clock_gettime=fixture_clock_gettime
    mock_usleep=fixture_usleep
    qd_log=fixture_qd_log
    set_transfer_allbytes=fixture_set_transfer_allbytes
    update_transfer_bytes=fixture_update_transfer_bytes
    qd_usb_send=fixture_usb_send
    sendSync=fixture_send_sync
    recvSync=fixture_recv_sync
)
add_executable(qdloader_exit_test exit_test.c ../upgrade.c $<TARGET_OBJECTS:qdloader_wtp_fixture>)
add_executable(qdloader_fbf_test fbf_test.c)
add_executable(qdloader_usbfs_test usbfs_test.c ../usbfs/usbfs.c)
target_link_options(qdloader_usbfs_test PRIVATE -Wl,--wrap=open,--wrap=read,--wrap=close,--wrap=ioctl,--wrap=realpath)
target_link_options(qdloader_exit_test PRIVATE -Wl,--wrap=open)
target_compile_definitions(qdloader_exit_test PRIVATE
    clock_gettime=mock_clock_gettime
    usleep=mock_usleep
    close=mock_close
    flock=mock_flock
)

foreach(target qdloader_wtp_test qdloader_wtp_fixture qdloader_exit_test qdloader_usbfs_test qdloader_fbf_test)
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
    reverse-order rom-reverse-order oversized-buffer ddr-variant ddr-no-match multi-image
)
    add_test(NAME qdloader.wtp.${test} COMMAND qdloader_wtp_test ${test})
    set_tests_properties(qdloader.wtp.${test} PROPERTIES TIMEOUT 10)
endforeach()

foreach(test
    success usage invalid-image open-failed early-io
    flash-timeout flash-error flash-io
    usb-not-recovered wrong-version close-after-flash no-target
    rom-handoff rom-handoff-timeout rom-repeat switch-flood query-driver-missing
    auto-normal auto-download auto-other-port auto-multiple auto-query-download manual-other-port
)
    add_test(NAME qdloader.exit.${test} COMMAND qdloader_exit_test ${test})
    set_tests_properties(qdloader.exit.${test} PROPERTIES TIMEOUT 10)
endforeach()


foreach(test restore-unbound claim-failed-restore restore-failed already-restored
    topology-ehci topology-ohci topology-other topology-downstream)
    add_test(NAME qdloader.usbfs.${test} COMMAND qdloader_usbfs_test ${test})
    set_tests_properties(qdloader.usbfs.${test} PROPERTIES TIMEOUT 10)
endforeach()

foreach(test aliases single-layout segmented-layout multiple-ddr truncated wrong-model erase-all overlap bad-chip too-many)
    add_test(NAME qdloader.fbf.${test} COMMAND qdloader_fbf_test ${test})
    set_tests_properties(qdloader.fbf.${test} PROPERTIES TIMEOUT 10)
endforeach()
