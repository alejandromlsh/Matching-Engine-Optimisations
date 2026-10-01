# Unit tests. Built twice from the same sources: unit_tests with the default
# configuration, unit_tests_nothp with the huge-page advice compiled out, so the
# ordinary-allocation fallback of HugePageArray is exercised by the whole suite.
find_package(Threads REQUIRED)

set(UNIT_TEST_SOURCES
    unit/test_matching_engine.cpp
    unit/test_book_edge_cases.cpp
    unit/test_flat_hash_map.cpp
    unit/test_tick_ladder.cpp
    unit/test_huge_page_array.cpp
    unit/test_line_reader.cpp
)

foreach(target IN ITEMS unit_tests unit_tests_nothp)
    add_executable(${target} ${UNIT_TEST_SOURCES})
    target_include_directories(${target} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}  # finds doctest.h in tests/
    )
    target_link_libraries(${target} PRIVATE engine_core Threads::Threads)  # test_line_reader uses std::thread
    add_test(NAME ${target} COMMAND ${target})
endforeach()
target_compile_definitions(unit_tests_nothp PRIVATE ME_HUGE_PAGES=0)

# Every tests/data/<name>.in must reproduce <name>.out (stdout) and <name>.err
# (stderr) byte for byte, with every executable. Run through bash so the test
# works even if the script lost its executable bit.
foreach(exe IN ITEMS matching_engine matching_engine_nothp matching_engine_baseline)
    add_test(NAME datasets_${exe}
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/check_datasets.sh
                $<TARGET_FILE:${exe}> ${CMAKE_CURRENT_SOURCE_DIR}/data
    )
endforeach()

# The dataset checker itself: it must reject an executable with the right
# streams but a nonzero exit status or a signal.
add_test(NAME check_datasets_selftest
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/check_datasets_selftest.sh
            $<TARGET_FILE:matching_engine> ${CMAKE_CURRENT_SOURCE_DIR}/data
)

# Out of memory at startup and while running: reported, exit status 2. Not with
# sanitizers, which reserve far more address space than the test's limit and
# handle impossible allocations themselves.
if(NOT ME_SANITIZE)
    add_executable(fatal_alloc_probe fatal_alloc_probe.cpp)
    target_link_libraries(fatal_alloc_probe PRIVATE engine_core)
    add_test(NAME fatal_errors
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/check_fatal_errors.sh
                $<TARGET_FILE:matching_engine> $<TARGET_FILE:fatal_alloc_probe>
                ${CMAKE_CURRENT_SOURCE_DIR}/data
    )
endif()


