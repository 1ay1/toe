# SPDX-License-Identifier: MIT
#
# Every test links only toe::toe and runs headless: no window, no GL context,
# no PTY, no fonts. That is a property of the library, not of the tests — the
# terminal is a pure function of (state, bytes), so asserting on it needs
# nothing but the model.

add_executable(parser_test parser_test.cpp)
target_link_libraries(parser_test PRIVATE toe::toe)
add_test(NAME parser COMMAND parser_test)

# Hostile input: UTF-8 interrupted by controls, oversize strings, 8-bit ST,
# the anywhere transitions -- and the fast paths equal to the state machine at
# every chunking, over random streams that include strings.
add_executable(parser_hardening_test parser_hardening_test.cpp)
target_link_libraries(parser_hardening_test PRIVATE toe::toe)
add_test(NAME parser_hardening COMMAND parser_hardening_test)

add_executable(screen_test screen_test.cpp)
target_link_libraries(screen_test PRIVATE toe::toe)
add_test(NAME screen COMMAND screen_test)

# Where features meet: margins x origin mode x pending wrap, line attributes
# x the two buffers x scrolling, marks x history x resize, the size bounds.
add_executable(screen_state_test screen_state_test.cpp)
target_link_libraries(screen_state_test PRIVATE toe::toe)
add_test(NAME screen_state COMMAND screen_state_test)

add_executable(widechar_test widechar_test.cpp)
target_link_libraries(widechar_test PRIVATE toe::toe)
add_test(NAME widechar COMMAND widechar_test)

add_executable(grapheme_test grapheme_test.cpp)
target_link_libraries(grapheme_test PRIVATE toe::toe)
# The UAX #29 conformance corpus (Unicode 17.0.0), vendored: always checked.
target_compile_definitions(grapheme_test PRIVATE TOE_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data")
add_test(NAME grapheme COMMAND grapheme_test)

add_executable(utf8_test utf8_test.cpp)
target_link_libraries(utf8_test PRIVATE toe::toe)
add_test(NAME utf8 COMMAND utf8_test)

add_executable(caps_test caps_test.cpp)
target_link_libraries(caps_test PRIVATE toe::toe)
add_test(NAME caps COMMAND caps_test)

add_executable(xcolor_test xcolor_test.cpp)
target_link_libraries(xcolor_test PRIVATE toe::toe)
add_test(NAME xcolor COMMAND xcolor_test)

add_executable(sgr_test sgr_test.cpp)
target_link_libraries(sgr_test PRIVATE toe::toe)
add_test(NAME sgr COMMAND sgr_test)

add_executable(color_test color_test.cpp)
target_link_libraries(color_test PRIVATE toe::toe)
add_test(NAME color COMMAND color_test)

add_executable(paint_test paint_test.cpp)
target_link_libraries(paint_test PRIVATE toe::toe)
add_test(NAME paint COMMAND paint_test)

add_executable(pack_test pack_test.cpp)
target_link_libraries(pack_test PRIVATE toe::toe)
add_test(NAME pack COMMAND pack_test)

add_executable(reattach_test reattach_test.cpp)
target_link_libraries(reattach_test PRIVATE toe::toe)
add_test(NAME reattach COMMAND reattach_test)

# THP (docs/THP.md): every message round-trips, the spec's test vector is
# byte-exact, the evolution rules hold, and the in-band carrier (base64,
# keys, the stdin scanner) is exact under any chunking.
add_executable(thp_test thp_test.cpp)
target_link_libraries(thp_test PRIVATE toe::toe)
add_test(NAME thp COMMAND thp_test)

# docs/thp-vectors.json (test vectors for a THP codec in any language) is what
# this codec writes: the file and the codec cannot part ways.
add_executable(thp_vectors_test thp_vectors_test.cpp)
target_link_libraries(thp_vectors_test PRIVATE toe::toe)
add_test(NAME thp_vectors COMMAND thp_vectors_test ${PROJECT_SOURCE_DIR}/docs/thp-vectors.json)
# ...and a codec written from the spec alone, in another language, reads them
# (tools/thp_vectors.py): the document is enough to implement from.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
  add_test(NAME thp_vectors_py
           COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/thp_vectors.py ${PROJECT_SOURCE_DIR}/docs/thp-vectors.json)
endif()
# thp-host (a whole host, no emulator) keeps the spec, as thp-check reads it.
if(TARGET thp-check AND TARGET thp-host)
  add_test(NAME thp_host
           COMMAND thp-check -- $<TARGET_FILE:thp-host> --stdio --socket ${CMAKE_CURRENT_BINARY_DIR}/thp-host-test/sock)
  set_tests_properties(thp_host PROPERTIES TIMEOUT 120)
  # ...and a terminal written from the spec alone (tools/thp_term.py) shows
  # thp-host's tabs, and passes thp-check --terminal: both halves checked by
  # code that shares nothing with what it checks.
  if(Python3_Interpreter_FOUND)
    add_test(NAME thp_term
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/thp_term_test.py ${PROJECT_SOURCE_DIR}/tools/thp_term.py
                     $<TARGET_FILE:thp-host> $<TARGET_FILE:thp-check> ${CMAKE_CURRENT_BINARY_DIR}/thp-term-test)
    set_tests_properties(thp_term PROPERTIES TIMEOUT 120)
  endif()
endif()

add_executable(graphics_test graphics_test.cpp)
target_link_libraries(graphics_test PRIVATE toe::toe)
add_test(NAME graphics COMMAND graphics_test)

add_executable(sbquery_test sbquery_test.cpp)
target_link_libraries(sbquery_test PRIVATE toe::toe)
add_test(NAME sbquery COMMAND sbquery_test)

add_executable(region_test region_test.cpp)
target_link_libraries(region_test PRIVATE toe::toe)
add_test(NAME region COMMAND region_test)

# The UTF-8 run path (parser + Screen::put_text) is only an optimisation:
# random streams fed in big chunks must equal the same fed byte by byte.
add_executable(text_run_test text_run_test.cpp)
target_link_libraries(text_run_test PRIVATE toe::toe)
add_test(NAME text_run COMMAND text_run_test)

# History spilled from the row ring into the line log reads back exactly as
# history kept in the ring.
add_executable(spill_test spill_test.cpp)
target_link_libraries(spill_test PRIVATE toe::toe)
add_test(NAME spill COMMAND spill_test)

# Robustness: no byte stream may crash, hang or corrupt the model. Most
# valuable under -DTOE_SANITIZE=ON, where a bad cell write becomes a failure.
add_executable(fuzz_test fuzz_test.cpp)
target_link_libraries(fuzz_test PRIVATE toe::toe)
add_test(NAME fuzz COMMAND fuzz_test)
set_tests_properties(fuzz PROPERTIES TIMEOUT 300)

# The libFuzzer targets (tests/fuzz): the parser (chunking-invariant, in
# range), the whole model (invariants after every op, resizes included) and
# the relay framing (a sequence's length never changes as bytes arrive).
# Always built as replay binaries run by ctest; with -DTOE_FUZZ=ON also as
# coverage-guided fuzzers.
foreach(_t parser screen sequence)
  add_executable(${_t}_fuzz_replay fuzz/${_t}_fuzz.cpp fuzz/replay_main.cpp)
  target_link_libraries(${_t}_fuzz_replay PRIVATE toe::toe)
  add_test(NAME ${_t}_fuzz_replay COMMAND ${_t}_fuzz_replay)
  set_tests_properties(${_t}_fuzz_replay PROPERTIES TIMEOUT 300)
  # every input a fuzzer ever broken toe with, kept: it must stay fixed
  if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/regressions/${_t})
    add_test(NAME ${_t}_fuzz_regressions COMMAND ${_t}_fuzz_replay ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/regressions/${_t})
  endif()
  if(TOE_FUZZ)
    add_executable(${_t}_fuzz fuzz/${_t}_fuzz.cpp)
    target_link_libraries(${_t}_fuzz PRIVATE toe::toe)
    target_link_options(${_t}_fuzz PRIVATE -fsanitize=fuzzer)
  endif()
endforeach()

# The damage keys (row_version, history_epoch) never hold still over a change:
# every cache built on them (hand's row memo, the minimap) relies on it.
add_executable(damage_test damage_test.cpp)
target_link_libraries(damage_test PRIVATE toe::toe)
add_test(NAME damage COMMAND damage_test)

add_executable(resize_test resize_test.cpp)
target_link_libraries(resize_test PRIVATE toe::toe)
add_test(NAME resize COMMAND resize_test)

# An inline program's live region is cropped, not rewrapped, by a resize:
# its redraw lands, a drag leaves no stale rows; streamed text still rewraps.
add_executable(live_region_test live_region_test.cpp)
target_link_libraries(live_region_test PRIVATE toe::toe)
add_test(NAME live_region COMMAND live_region_test)

# A resize is a pure function: thousands of random screens x random resizes,
# every observable bit folded into one digest checked against a golden from
# the reference reflow. Speed work on reflow must leave it unchanged.
add_executable(reflow_oracle_test reflow_oracle_test.cpp)
target_link_libraries(reflow_oracle_test PRIVATE toe::toe)
add_test(NAME reflow_oracle COMMAND reflow_oracle_test)

# LineLog's row view against a naive re-wrap: owned and in-place lines, every
# width, eviction, drop_back, extend/take of the open line.
add_executable(linelog_test linelog_test.cpp)
target_link_libraries(linelog_test PRIVATE toe::toe)
add_test(NAME linelog COMMAND linelog_test)

# Nothing in the scrollback is lost on resize, at a host's real sizes (10k
# scrollback, prompts, thousands of lines, drags, the alternate screen).
add_executable(history_resize_test history_resize_test.cpp)
target_link_libraries(history_resize_test PRIVATE toe::toe)
add_test(NAME history_resize COMMAND history_resize_test)

add_executable(tea_test tea_test.cpp)
target_link_libraries(tea_test PRIVATE toe::toe)
add_test(NAME tea COMMAND tea_test)
add_executable(clipboard_test clipboard_test.cpp)
target_link_libraries(clipboard_test PRIVATE toe::toe)
add_test(NAME clipboard COMMAND clipboard_test)

add_executable(command_log_test command_log_test.cpp)
target_link_libraries(command_log_test PRIVATE toe::toe)
add_test(NAME command_log COMMAND command_log_test)

add_executable(redact_test redact_test.cpp)
target_link_libraries(redact_test PRIVATE toe::toe)
add_test(NAME redact COMMAND redact_test)

add_executable(keymap_test keymap_test.cpp)
target_link_libraries(keymap_test PRIVATE toe::toe)
add_test(NAME keymap COMMAND keymap_test)

# simd_scan.hpp is header-only; include the tree directly.
add_executable(simd_scan_test simd_scan_test.cpp)
target_include_directories(simd_scan_test PRIVATE "${PROJECT_SOURCE_DIR}/include")
add_test(NAME simd_scan COMMAND simd_scan_test)

# Throughput benchmarks. NOT tests (they assert nothing) -- built so a change
# can be measured rather than guessed at. Best-of-N internally, because
# run-to-run noise on a laptop exceeds most real wins.
add_executable(throughput_bench EXCLUDE_FROM_ALL throughput_bench.cpp)
target_link_libraries(throughput_bench PRIVATE toe::toe)
add_executable(scroll_bench EXCLUDE_FROM_ALL scroll_bench.cpp)
target_link_libraries(scroll_bench PRIVATE toe::toe)
add_executable(yes_bench EXCLUDE_FROM_ALL yes_bench.cpp)
target_link_libraries(yes_bench PRIVATE toe::toe)
# an agent's session at 1k/10k/100k history caps: output with history full,
# a width drag, ED3 + transcript reprint (cost must not grow with the cap)
add_executable(full_history_bench EXCLUDE_FROM_ALL full_history_bench.cpp)
target_link_libraries(full_history_bench PRIVATE toe::toe)
add_executable(agent_bench EXCLUDE_FROM_ALL agent_bench.cpp)
target_link_libraries(agent_bench PRIVATE toe::toe)
add_executable(resize_bench EXCLUDE_FROM_ALL resize_bench.cpp)
target_link_libraries(resize_bench PRIVATE toe::toe)
add_executable(prof_bench EXCLUDE_FROM_ALL prof_bench.cpp)
target_link_libraries(prof_bench PRIVATE toe::toe)

add_executable(flood_bench EXCLUDE_FROM_ALL flood_bench.cpp)
target_link_libraries(flood_bench PRIVATE toe::toe)

add_executable(scroll_cost EXCLUDE_FROM_ALL scroll_cost.cpp)
target_link_libraries(scroll_cost PRIVATE toe::toe)
