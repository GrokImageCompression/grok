# Copyright (C) 2016-2026 Grok Image Compression Inc.
#
# This source code is free software: you can redistribute it and/or modify
# it under the terms of the GNU Affero General Public License, version 3,
# as published by the Free Software Foundation.
#
# This source code is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
# GNU Affero General Public License for more details.
#
# You should have received a copy of the GNU Affero General Public License
# along with this program. If not, see <http://www.gnu.org/licenses/>.


include_directories(
  ${CMAKE_CURRENT_BINARY_DIR}/../src/lib/core # grk_config.h
  ${CMAKE_CURRENT_BINARY_DIR}/../src/bin/ # grk_apps_config.h
  ${CMAKE_CURRENT_BINARY_DIR}/../src/lib/codec/ # grk_apps_config.h
  ${GROK_SOURCE_DIR}/src/lib/codec
  ${GROK_SOURCE_DIR}/src/lib/core
  ${GROK_SOURCE_DIR}/src/include
  ${GROK_SOURCE_DIR}/src/include/CLI11/include
)
find_package(Threads REQUIRED)

add_executable(compare_images compare_images.cpp)
target_link_libraries(compare_images ${GROK_CODEC_NAME})

add_executable(image_canon_dump image_canon_dump.cpp)
target_link_libraries(image_canon_dump ${GROK_CODEC_NAME})

add_executable(compare_dump_files compare_dump_files.cpp GrkCompareDumpFiles.cpp )
target_link_libraries(compare_dump_files ${GROK_CORE_NAME} spdlog::spdlog)

add_executable(j2k_random_tile_access j2k_random_tile_access.cpp GrkRandomTileAccess.cpp)
target_link_libraries(j2k_random_tile_access ${GROK_CORE_NAME} spdlog::spdlog)

add_executable(j2k_multi_region_decompress j2k_multi_region_decompress.cpp GrkMultiRegionDecompress.cpp)
target_link_libraries(j2k_multi_region_decompress ${GROK_CORE_NAME} spdlog::spdlog)

add_executable(grk_lru_cache_test grk_lru_cache_test.cpp GrkLRUCacheTest.cpp)
target_include_directories(grk_lru_cache_test PRIVATE
  ${GROK_SOURCE_DIR}/src/lib/core/cache
  ${GROK_SOURCE_DIR}/src/lib/core/t2
  ${CMAKE_BINARY_DIR}/src/lib/core
)
target_link_libraries(grk_lru_cache_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_lru_cache_test COMMAND grk_lru_cache_test)

add_executable(grk_per_layer_values_test grk_per_layer_values_test.cpp GrkPerLayerValuesTest.cpp)
target_include_directories(grk_per_layer_values_test PRIVATE
  ${GROK_SOURCE_DIR}/src/lib/core/t1/codeblock
  ${GROK_SOURCE_DIR}/src/lib/core/t1/part1/block_coder
  ${GROK_SOURCE_DIR}/src/lib/core/util
  ${CMAKE_BINARY_DIR}/src/lib/core
)
target_link_libraries(grk_per_layer_values_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_per_layer_values_test COMMAND grk_per_layer_values_test)

add_executable(grk_subband_precinct_bounds_test GrkSubbandPrecinctBoundsTest.cpp)
target_link_libraries(grk_subband_precinct_bounds_test ${GROK_CORE_NAME})
if(WIN32)
  target_link_libraries(grk_subband_precinct_bounds_test psapi)
endif()
add_test(NAME grk_subband_precinct_bounds_test
  COMMAND grk_subband_precinct_bounds_test
          ${CMAKE_CURRENT_SOURCE_DIR}/data/clusterfuzz-testcase-minimized-grk_decompress_mercury_fuzzer-6604709025349632)
set_tests_properties(grk_subband_precinct_bounds_test PROPERTIES TIMEOUT 60)

add_executable(grk_dwt_bench grk_dwt_bench.cpp)
target_link_libraries(grk_dwt_bench ${GROK_CORE_NAME})

add_executable(grk_concurrency_test grk_concurrency_test.cpp GrkConcurrencyTest.cpp)
target_include_directories(grk_concurrency_test PRIVATE
  ${CMAKE_BINARY_DIR}/src/lib/core
)
target_link_libraries(grk_concurrency_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_concurrency_test COMMAND grk_concurrency_test)

add_executable(compare_raw_files compare_raw_files.cpp GrkCompareRawFiles.cpp)
target_link_libraries(compare_raw_files ${GROK_CORE_NAME} spdlog::spdlog)

add_executable(grk_rate_control_test GrkRateControlTest.cpp)
target_link_libraries(grk_rate_control_test ${GROK_CORE_NAME})
add_test(NAME grk_rate_control_test COMMAND grk_rate_control_test)

add_executable(grk_slope_hint_bracket_test GrkSlopeHintBracketTest.cpp)
target_link_libraries(grk_slope_hint_bracket_test ${GROK_CORE_NAME})
add_test(NAME grk_slope_hint_bracket_test COMMAND grk_slope_hint_bracket_test)

# synthesizes its own image, so it needs no GRK_DATA_ROOT
add_executable(grk_progressive_rate_control_test GrkProgressiveRateControlTest.cpp)
target_link_libraries(grk_progressive_rate_control_test ${GROK_CORE_NAME})
add_test(NAME grk_progressive_rate_control_test COMMAND grk_progressive_rate_control_test)

# synthesizes its own image, so it needs no GRK_DATA_ROOT
add_executable(grk_imf_tile_part_rate_control_test GrkImfTilePartRateControlTest.cpp)
target_link_libraries(grk_imf_tile_part_rate_control_test ${GROK_CORE_NAME})
add_test(NAME grk_imf_tile_part_rate_control_test COMMAND grk_imf_tile_part_rate_control_test)

# synthesizes its own image, so it needs no GRK_DATA_ROOT
add_executable(grk_compress_data_type_test GrkCompressDataTypeTest.cpp)
target_link_libraries(grk_compress_data_type_test ${GROK_CORE_NAME})
add_test(NAME grk_compress_data_type_test COMMAND grk_compress_data_type_test)

# the POC option is parsed before the layer rates, so its layer bound must not
# be clamped to the default layer count
if(GRK_DATA_ROOT)
  add_test(NAME grk_compress_cli_poc_layers
    COMMAND grk_compress -i ${GRK_DATA_ROOT}/input/nonregression/Bretagne1.ppm
      -o ${CMAKE_CURRENT_BINARY_DIR}/cli_poc_layers.j2k -n 4 -r 40,20,1
      -P T0=0,0,2,2,3,RLCP/T0=0,0,3,4,3,CPRL)
endif()

# a single layer whose every-pass trial fails reuses its last measured layout,
# so that trial must leave the packet lengths for the PLT marker intact
if(GRK_DATA_ROOT)
  add_test(NAME grk_compress_plt_rate_test
    COMMAND grk_compress -i ${GRK_DATA_ROOT}/input/nonregression/Bretagne2.ppm
      -o ${CMAKE_CURRENT_BINARY_DIR}/plt_rate.j2k -t 64,64 -I -L -r 4)
endif()

add_executable(grk_compress_ht_test GrkCompressHTTest.cpp)
target_link_libraries(grk_compress_ht_test ${GROK_CODEC_NAME} ${GROK_CORE_NAME})
add_test(NAME grk_compress_ht_test
  COMMAND grk_compress_ht_test $<TARGET_FILE:grk_decompress> cpu)

# synthesizes its own frames, so it needs no GRK_DATA_ROOT
add_executable(grk_cinema_eight_bit_test GrkCinemaEightBitTest.cpp)
target_link_libraries(grk_cinema_eight_bit_test ${GROK_CORE_NAME})
add_test(NAME grk_cinema_eight_bit_test COMMAND grk_cinema_eight_bit_test)

# the accelerator plugin under grk_compress and grk_decompress on memory buffers;
# needs the plugin library and a device, so only with the loader built
if(GRK_BUILD_PLUGIN_LOADER)
  add_executable(grk_plugin_memory_test GrkPluginMemoryTest.cpp)
  target_link_libraries(grk_plugin_memory_test ${GROK_CORE_NAME})
  # what a cpu_only compress and decompress have to match, written without the plugin
  add_test(NAME grk_plugin_cpu_only_reference
    COMMAND grk_plugin_memory_test --write-cpu-only-reference ${CMAKE_CURRENT_BINARY_DIR})
  set_tests_properties(grk_plugin_cpu_only_reference PROPERTIES
    ENVIRONMENT "GRK_NO_PLUGIN=1" FIXTURES_SETUP plugin_cpu_only_reference)
  add_test(NAME grk_plugin_memory_test
    COMMAND grk_plugin_memory_test ${CMAKE_CURRENT_BINARY_DIR})
  set_tests_properties(grk_plugin_memory_test PROPERTIES
    ENVIRONMENT "GRK_PLUGIN_PATH=${CMAKE_LIBRARY_OUTPUT_DIRECTORY}"
    FIXTURES_REQUIRED plugin_cpu_only_reference)

  add_executable(grk_plugin_batch_memory_test GrkPluginBatchMemoryTest.cpp)
  target_link_libraries(grk_plugin_batch_memory_test ${GROK_CORE_NAME})
  add_test(NAME grk_plugin_batch_memory_test COMMAND grk_plugin_batch_memory_test)
  set_tests_properties(grk_plugin_batch_memory_test PROPERTIES
    ENVIRONMENT "GRK_PLUGIN_PATH=${CMAKE_LIBRARY_OUTPUT_DIRECTORY}")

  add_executable(grk_plugin_batch_file_test GrkPluginBatchFileTest.cpp)
  target_link_libraries(grk_plugin_batch_file_test ${GROK_CORE_NAME})
  add_test(NAME grk_plugin_batch_file_test
    COMMAND grk_plugin_batch_file_test $<TARGET_FILE:grk_decompress>)
  set_tests_properties(grk_plugin_batch_file_test PROPERTIES
    ENVIRONMENT "GRK_PLUGIN_PATH=${CMAKE_LIBRARY_OUTPUT_DIRECTORY}")
  add_test(NAME grk_plugin_compress_ht_test
    COMMAND grk_compress_ht_test $<TARGET_FILE:grk_decompress> plugin)
  # a batch that never finishes hangs
  # random delays start batch file readers after the batch compress call has returned
  set_tests_properties(grk_plugin_compress_ht_test PROPERTIES TIMEOUT 120
    ENVIRONMENT "GRK_PLUGIN_PATH=${CMAKE_LIBRARY_OUTPUT_DIRECTORY};GPUP_CHAOS=50000")

  # player frame rate on one code stream, not a test
  add_executable(grk_plugin_player_bench grk_plugin_player_bench.cpp)
  target_link_libraries(grk_plugin_player_bench ${GROK_CORE_NAME})
endif()

# synthesizes its own codestream, so it needs no GRK_DATA_ROOT
add_executable(grk_int16_eligibility_test GrkInt16EligibilityTest.cpp)
target_link_libraries(grk_int16_eligibility_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_int16_eligibility_test COMMAND grk_int16_eligibility_test)

add_executable(grk_sycc_rounding_test GrkSyccRoundingTest.cpp)
target_include_directories(grk_sycc_rounding_test PRIVATE
  ${GROK_SOURCE_DIR}/src/lib/core/util
  ${CMAKE_BINARY_DIR}/src/lib/core
)
target_link_libraries(grk_sycc_rounding_test ${GROK_CORE_NAME})
add_test(NAME grk_sycc_rounding_test COMMAND grk_sycc_rounding_test)

add_executable(grk_corrupt_stream_determinism_test GrkCorruptStreamDeterminismTest.cpp)
target_link_libraries(grk_corrupt_stream_determinism_test ${GROK_CORE_NAME})
if(GRK_DATA_ROOT)
  add_test(NAME grk_corrupt_stream_determinism_test
    COMMAND grk_corrupt_stream_determinism_test
            ${GRK_DATA_ROOT}/input/nonregression/crash-ea90940e12a27e75c1a9aaa7c39079c43576f175)
endif()

add_executable(grk_decode_peak_memory_test GrkDecodePeakMemoryTest.cpp)
target_link_libraries(grk_decode_peak_memory_test ${GROK_CORE_NAME})
if(GRK_DATA_ROOT)
  add_test(NAME grk_truncated_components_memory_test
    COMMAND grk_decode_peak_memory_test
            ${GRK_DATA_ROOT}/input/nonregression/oom-dd67eec3c81d56b3dec670a93acfe50fe88d03c6)
endif()

# OSS-Fuzz OOM: 8192x8192 code block grid per precinct, tag trees must only allocate touched nodes
if(GRK_DATA_ROOT)
  add_test(NAME grk_huge_precinct_tagtree_memory_test
    COMMAND grk_decode_peak_memory_test
            ${GRK_DATA_ROOT}/input/nonregression/oom-a7167864c261ba3ab1e31def07c9e813d725c92e)
endif()

# OSS-Fuzz OOM: 1400 precincts of 8192x8192 code blocks, block and tag tree tables must hold only touched entries
if(GRK_DATA_ROOT)
  add_test(NAME grk_huge_precinct_directory_memory_test
    COMMAND grk_decode_peak_memory_test
            ${GRK_DATA_ROOT}/input/nonregression/clusterfuzz-testcase-minimized-grk_decompress_fuzzer-4675574644408320)
endif()

add_executable(grk_huge_grid_touch_memory_test GrkHugeGridTouchMemoryTest.cpp)
target_include_directories(grk_huge_grid_touch_memory_test PRIVATE
  ${GROK_SOURCE_DIR}/src/lib/core/t1_t2
  ${GROK_SOURCE_DIR}/src/lib/core/t2
  ${GROK_SOURCE_DIR}/src/lib/core/util
)
add_test(NAME grk_huge_grid_touch_memory_test COMMAND grk_huge_grid_touch_memory_test)

add_executable(grk_aligned_alloc_overflow_test GrkAlignedAllocOverflowTest.cpp)
target_link_libraries(grk_aligned_alloc_overflow_test Threads::Threads)
add_test(NAME grk_aligned_alloc_overflow_test COMMAND grk_aligned_alloc_overflow_test)

# OSS-Fuzz OOM: 65535 tiles of 257 components
if(GRK_DATA_ROOT)
  add_test(NAME grk_many_tiles_mercury_memory_test
    COMMAND grk_decode_peak_memory_test
            ${GRK_DATA_ROOT}/input/nonregression/oom-14c02d51a36e10efc2ec1b6e2bed5912daa81cba
            --decode-may-fail)
endif()

# OSS-Fuzz OOM: 54237 tiles that the TLM lists no tile parts for
if(GRK_DATA_ROOT)
  add_test(NAME grk_tlm_empty_tiles_memory_test
    COMMAND grk_decode_peak_memory_test
            ${GRK_DATA_ROOT}/input/nonregression/oom-85086171138d2b7b713fe726964faf81351b66b4
            --decode-may-fail --peak-rss-limit-mb=200)
endif()

add_executable(grk_rescale_test GrkRescaleTest.cpp)
target_include_directories(grk_rescale_test PRIVATE
  ${GROK_SOURCE_DIR}/src/lib/core/util
  ${CMAKE_BINARY_DIR}/src/lib/core
)
target_link_libraries(grk_rescale_test ${GROK_CORE_NAME})
add_test(NAME grk_rescale_test COMMAND grk_rescale_test)

if(GRK_BUILD_MERCURY)
  if(BUILD_SHARED_LIBS AND CMAKE_EXECUTABLE_FORMAT STREQUAL "ELF" AND CMAKE_NM)
    add_test(NAME grk_mercury_elf_symbols_test
      COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DLIBRARY=$<TARGET_FILE:${GROK_CORE_NAME}>
              -P ${CMAKE_CURRENT_SOURCE_DIR}/GrkMercuryElfSymbolsTest.cmake)
  endif()

  add_executable(grk_mercury_stream_input_test GrkMercuryStreamInputTest.cpp)
  target_link_libraries(grk_mercury_stream_input_test ${GROK_CORE_NAME} spdlog::spdlog)
  if(GRK_DATA_ROOT)
    add_test(NAME grk_mercury_stream_input_test
      COMMAND grk_mercury_stream_input_test ${GRK_DATA_ROOT}/input/nonregression/foo.j2k)
    # jp2 puts the codestream at a non-zero offset, so first_sot_off is non-zero
    add_test(NAME grk_mercury_stream_input_jp2_test
      COMMAND grk_mercury_stream_input_test ${GRK_DATA_ROOT}/input/nonregression/cinema129x129.jp2)
  endif()

  add_executable(grk_mercury_reduce_test GrkMercuryReduceTest.cpp)
  target_link_libraries(grk_mercury_reduce_test ${GROK_CORE_NAME} spdlog::spdlog)
  if(GRK_DATA_ROOT)
    add_test(NAME grk_mercury_reduce_test
      COMMAND grk_mercury_reduce_test ${GRK_DATA_ROOT}/input/nonregression/foo.j2k)
    # 9/7: stopping the synthesis chain early changes the per-level gain
    # normalization, so compare within the A/B sweep's peak tolerance
    add_test(NAME grk_mercury_reduce_irreversible_test
      COMMAND grk_mercury_reduce_test ${GRK_DATA_ROOT}/input/nonregression/foo_irrev.j2k
              --irreversible)
  endif()

  add_executable(grk_mercury_forward_dwt_test GrkMercuryForwardDwtTest.cpp)
  target_link_libraries(grk_mercury_forward_dwt_test ${GROK_CORE_NAME})
  add_test(NAME grk_mercury_forward_dwt_test COMMAND grk_mercury_forward_dwt_test)

  add_executable(grk_mq_truncation_test GrkMqTruncationTest.cpp)
  target_link_libraries(grk_mq_truncation_test ${GROK_CORE_NAME})
  add_test(NAME grk_mq_truncation_test COMMAND grk_mq_truncation_test)

  add_executable(grk_mercury_forward_ict_test GrkMercuryForwardIctTest.cpp)
  target_link_libraries(grk_mercury_forward_ict_test ${GROK_CORE_NAME})
  add_test(NAME grk_mercury_forward_ict_test COMMAND grk_mercury_forward_ict_test)

  add_executable(grk_mercury_dci_encode_test GrkMercuryDciEncodeTest.cpp)
  target_link_libraries(grk_mercury_dci_encode_test ${GROK_CORE_NAME})
  add_test(NAME grk_mercury_dci_encode_test COMMAND grk_mercury_dci_encode_test)

  add_executable(grk_mercury_tile_encode_test GrkMercuryTileEncodeTest.cpp)
  target_link_libraries(grk_mercury_tile_encode_test ${GROK_CORE_NAME} ${LCMS_LIBNAME})
  target_include_directories(grk_mercury_tile_encode_test PRIVATE ${LCMS_INCLUDE_DIRNAME})
  add_test(NAME grk_mercury_tile_encode_test COMMAND grk_mercury_tile_encode_test)

  # synthesizes its own codestreams, so it needs no GRK_DATA_ROOT
  add_executable(grk_mercury_progressions_test GrkMercuryProgressionsTest.cpp)
  target_link_libraries(grk_mercury_progressions_test ${GROK_CORE_NAME} spdlog::spdlog)
  add_test(NAME grk_mercury_progressions_test COMMAND grk_mercury_progressions_test)

  add_executable(grk_mercury_layers_test GrkMercuryLayersTest.cpp)
  target_link_libraries(grk_mercury_layers_test ${GROK_CORE_NAME} spdlog::spdlog)
  if(GRK_DATA_ROOT)
    # 16 reversible quality layers, so every truncation point is exercised
    add_test(NAME grk_mercury_layers_test
      COMMAND grk_mercury_layers_test ${GRK_DATA_ROOT}/input/nonregression/pacs.ge.j2k)
  endif()

  add_executable(grk_mercury_tile_samples_test GrkMercuryTileSamplesTest.cpp)
  target_link_libraries(grk_mercury_tile_samples_test ${GROK_CORE_NAME})
  add_test(NAME grk_mercury_tile_samples_test COMMAND grk_mercury_tile_samples_test)

  add_executable(grk_mercury_tile_bytes_test GrkMercuryTileBytesTest.cpp)
  target_link_libraries(grk_mercury_tile_bytes_test ${GROK_CORE_NAME})
  add_test(NAME grk_mercury_tile_bytes_test COMMAND grk_mercury_tile_bytes_test)

  # synthesizes its own codestream, so it needs no GRK_DATA_ROOT
  add_executable(grk_mercury_tile_row_race_test GrkMercuryTileRowRaceTest.cpp)
  target_link_libraries(grk_mercury_tile_row_race_test ${GROK_CORE_NAME} spdlog::spdlog)
  add_test(NAME grk_mercury_tile_row_race_test COMMAND grk_mercury_tile_row_race_test)

  # synthesizes its own codestream, so it needs no GRK_DATA_ROOT
  add_executable(grk_repeat_decompress_test GrkRepeatDecompressTest.cpp)
  target_link_libraries(grk_repeat_decompress_test ${GROK_CORE_NAME} spdlog::spdlog)
  add_test(NAME grk_repeat_decompress_test COMMAND grk_repeat_decompress_test)

  # synthesizes its own codestreams, so it needs no GRK_DATA_ROOT
  add_executable(grk_mercury_window_test GrkMercuryWindowTest.cpp)
  target_link_libraries(grk_mercury_window_test ${GROK_CORE_NAME} spdlog::spdlog)
  add_test(NAME grk_mercury_window_test COMMAND grk_mercury_window_test)

  # synthesizes its own codestream, so it needs no GRK_DATA_ROOT
  add_executable(grk_mercury_plt_test GrkMercuryPltTest.cpp)
  target_link_libraries(grk_mercury_plt_test ${GROK_CORE_NAME} spdlog::spdlog)
  add_test(NAME grk_mercury_plt_test COMMAND grk_mercury_plt_test)

  # synthesizes its own codestreams, so it needs no GRK_DATA_ROOT
  add_executable(grk_mercury_precinct_clamp_test GrkMercuryPrecinctClampTest.cpp)
  target_link_libraries(grk_mercury_precinct_clamp_test ${GROK_CORE_NAME} spdlog::spdlog)
  add_test(NAME grk_mercury_precinct_clamp_test COMMAND grk_mercury_precinct_clamp_test)

  # synthesizes its own codestream, so it needs no GRK_DATA_ROOT
  add_executable(grk_mercury_roi_bail_test GrkMercuryRoiBailTest.cpp)
  target_link_libraries(grk_mercury_roi_bail_test ${GROK_CORE_NAME} spdlog::spdlog)
  add_test(NAME grk_mercury_roi_bail_test COMMAND grk_mercury_roi_bail_test)

  add_executable(grk_mercury_coc_test GrkMercuryCocTest.cpp)
  target_link_libraries(grk_mercury_coc_test ${GROK_CORE_NAME} spdlog::spdlog)
  if(GRK_DATA_ROOT)
    # 3 components with 7, 8 and 9 resolutions and two code-block sizes
    add_test(NAME grk_mercury_coc_test
      COMMAND grk_mercury_coc_test ${GRK_DATA_ROOT}/input/conformance/p0_08.j2k)
  endif()

  add_executable(grk_mercury_part_one_modes_test GrkMercuryCocTest.cpp)
  target_link_libraries(grk_mercury_part_one_modes_test ${GROK_CORE_NAME} spdlog::spdlog)
  if(GRK_DATA_ROOT)
    foreach(part_one_modes_stream
            c1_mono.j2c
            c2_mono.j2c
            p0_02.j2k
            p0_12.j2k)
      add_test(NAME grk_mercury_part_one_modes_test_${part_one_modes_stream}
        COMMAND grk_mercury_part_one_modes_test
                ${GRK_DATA_ROOT}/input/conformance/${part_one_modes_stream})
    endforeach()
  endif()

  # synthesizes its own codestream, so it needs no GRK_DATA_ROOT
  add_executable(grk_mercury_poc_test GrkMercuryPocTest.cpp)
  target_link_libraries(grk_mercury_poc_test ${GROK_CORE_NAME} spdlog::spdlog)
  add_test(NAME grk_mercury_poc_test COMMAND grk_mercury_poc_test)
  if(GRK_DATA_ROOT)
    foreach(tile_part_poc_stream
            e1_colr.j2c
            p0_07.j2k)
      add_test(NAME grk_mercury_tile_part_poc_test_${tile_part_poc_stream}
        COMMAND grk_mercury_part_one_modes_test
                ${GRK_DATA_ROOT}/input/conformance/${tile_part_poc_stream})
    endforeach()
  endif()

  # synthesizes its own codestream, so it needs no GRK_DATA_ROOT
  add_executable(grk_mercury_subsampling_test GrkMercurySubsamplingTest.cpp)
  target_link_libraries(grk_mercury_subsampling_test ${GROK_CORE_NAME} spdlog::spdlog)
  add_test(NAME grk_mercury_subsampling_test COMMAND grk_mercury_subsampling_test)

  add_executable(grk_mercury_psot_zero_test GrkMercuryPsotZeroTest.cpp)
  target_link_libraries(grk_mercury_psot_zero_test ${GROK_CORE_NAME} spdlog::spdlog)
  if(GRK_DATA_ROOT)
    # last tile-part with Psot=0, running to the EOC (T.800 A.4.2)
    foreach(psot_zero_stream
            Cannotreaddatawithnosizeknown.j2k
            illegalcolortransform.j2k
            MarkerIsNotCompliant.j2k
            123.j2c
            bug.j2c)
      add_test(NAME grk_mercury_psot_zero_test_${psot_zero_stream}
        COMMAND grk_mercury_psot_zero_test
                ${GRK_DATA_ROOT}/input/nonregression/${psot_zero_stream})
    endforeach()
  endif()

  add_executable(grk_mercury_tile_header_test GrkMercuryTileHeaderTest.cpp)
  target_link_libraries(grk_mercury_tile_header_test ${GROK_CORE_NAME} spdlog::spdlog)
  if(GRK_DATA_ROOT)
    # tile-part COD/COC/QCD/QCC differing from the main header's
    foreach(tile_header_stream
            nonregression/Bretagne2.j2k
            nonregression/j2k32.j2k
            nonregression/movie_00000.j2k
            nonregression/movie_00001.j2k
            nonregression/movie_00002.j2k
            nonregression/orb-blue10-lin-j2k.j2k
            nonregression/orb-blue10-win-j2k.j2k
            nonregression/orb-blue10-lin-jp2.jp2
            nonregression/orb-blue10-win-jp2.jp2
            conformance/f1_mono.j2c
            conformance/f2_mono.j2c
            conformance/d2_colr.j2c)
      get_filename_component(tile_header_name ${tile_header_stream} NAME)
      add_test(NAME grk_mercury_tile_header_test_${tile_header_name}
        COMMAND grk_mercury_tile_header_test
                ${GRK_DATA_ROOT}/input/${tile_header_stream})
    endforeach()
  endif()

  add_executable(grk_mercury_composite_type_test GrkMercuryCompositeTypeTest.cpp)
  target_link_libraries(grk_mercury_composite_type_test ${GROK_CORE_NAME} spdlog::spdlog)
  if(GRK_DATA_ROOT)
    add_test(NAME grk_mercury_composite_type_test
      COMMAND grk_mercury_composite_type_test
              ${GRK_DATA_ROOT}/input/nonregression/clusterfuzz-testcase-minimized-grk_decompress_mercury_fuzzer-6270477761576960)
  endif()
endif()

# synthesizes its own codestream, so it needs no GRK_DATA_ROOT
add_executable(grk_tile_part_rejection_race_test GrkTilePartRejectionRaceTest.cpp)
target_link_libraries(grk_tile_part_rejection_race_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_tile_part_rejection_race_test COMMAND grk_tile_part_rejection_race_test)

add_executable(grk_marker_or_end_after_tile_part_test GrkMarkerOrEndAfterTilePartTest.cpp)
target_link_libraries(grk_marker_or_end_after_tile_part_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_marker_or_end_after_tile_part_test COMMAND grk_marker_or_end_after_tile_part_test)

# Regression for an OSS-Fuzz leak: a late tile part of an already-scheduled tile
# re-initialized the tile while its decompress was running, leaking precincts and
# racing the tile release into a use-after-free.
add_executable(grk_late_tile_part_reschedule_test GrkLateTilePartRescheduleTest.cpp)
target_link_libraries(grk_late_tile_part_reschedule_test ${GROK_CORE_NAME} spdlog::spdlog)
if(GRK_DATA_ROOT)
  add_test(NAME grk_late_tile_part_reschedule_test
    COMMAND grk_late_tile_part_reschedule_test
            ${GRK_DATA_ROOT}/input/nonregression/clusterfuzz-testcase-minimized-grk_decompress_fuzzer-6359702766944256)
  set_tests_properties(grk_late_tile_part_reschedule_test PROPERTIES TIMEOUT 120)
endif()

# Regression for a CIFuzz heap overread: a termall pass signalled with zero bytes
add_executable(grk_termall_zero_length_segment_test GrkTermallZeroLengthSegmentTest.cpp)
target_link_libraries(grk_termall_zero_length_segment_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_termall_zero_length_segment_test
  COMMAND grk_termall_zero_length_segment_test
          ${CMAKE_CURRENT_SOURCE_DIR}/data/termall_zero_length_segment.j2k)
set_tests_properties(grk_termall_zero_length_segment_test PROPERTIES TIMEOUT 60)

# Regression for an OSS-Fuzz null read: a bypass code block with no data in its early segments
add_executable(grk_part1_missing_segment_data_test GrkPart1MissingSegmentDataTest.cpp)
target_link_libraries(grk_part1_missing_segment_data_test ${GROK_CORE_NAME})
add_test(NAME grk_part1_missing_segment_data_test
  COMMAND grk_part1_missing_segment_data_test
          ${CMAKE_CURRENT_SOURCE_DIR}/data/clusterfuzz-testcase-minimized-grk_decompress_fuzzer-5409749750054912)
set_tests_properties(grk_part1_missing_segment_data_test PROPERTIES TIMEOUT 60)

# Regression for an OSS-Fuzz timeout: a bogus precinct grid with PLT markers made
# T2 packet parsing skip corrupt packets across the whole grid without end. The
# test must RETURN; the TIMEOUT turns a regression hang into a failure.
add_executable(grk_t2_corrupt_packet_bound_test GrkT2CorruptPacketBoundTest.cpp)
target_link_libraries(grk_t2_corrupt_packet_bound_test ${GROK_CORE_NAME} spdlog::spdlog)
if(GRK_DATA_ROOT)
  add_test(NAME grk_t2_corrupt_packet_bound_test
    COMMAND grk_t2_corrupt_packet_bound_test
            ${GRK_DATA_ROOT}/input/nonregression/clusterfuzz-testcase-minimized-grk_decompress_mercury_fuzzer-6491002333102080)
  set_tests_properties(grk_t2_corrupt_packet_bound_test PROPERTIES TIMEOUT 60)
endif()

# Regression for an OSS-Fuzz timeout: mercury bails, then classic walks a
# 1x137 grid of huge tiles. The test must RETURN; the TIMEOUT turns a
# regression hang into a failure.
add_executable(grk_mercury_fuzzer_timeout_test GrkMercuryFuzzerTimeoutTest.cpp)
target_link_libraries(grk_mercury_fuzzer_timeout_test ${GROK_CORE_NAME} spdlog::spdlog)
if(GRK_DATA_ROOT)
  add_test(NAME grk_mercury_fuzzer_timeout_test
    COMMAND grk_mercury_fuzzer_timeout_test
            ${GRK_DATA_ROOT}/input/nonregression/clusterfuzz-testcase-minimized-grk_decompress_mercury_fuzzer-6523675860598784)
  set_tests_properties(grk_mercury_fuzzer_timeout_test PROPERTIES TIMEOUT 60)
  # OSS-Fuzz timeout: RLCP tall tile, 1024x1024 window
  add_test(NAME grk_mercury_fuzzer_timeout_tagtree_test
    COMMAND grk_mercury_fuzzer_timeout_test
            ${GRK_DATA_ROOT}/input/nonregression/clusterfuzz-testcase-minimized-grk_decompress_mercury_fuzzer-5119630834991104)
  set_tests_properties(grk_mercury_fuzzer_timeout_tagtree_test PROPERTIES TIMEOUT 60)
endif()

# Regression for an OSS-Fuzz timeout: an RPCL tile 2.2 billion columns wide with
# component dy=255 made the packet iterator scan every x on a row that aligns to
# no precinct. The test must RETURN; the TIMEOUT turns a regression hang into a
# failure.
add_executable(grk_packet_iter_row_skip_test GrkPacketIterRowSkipTest.cpp)
target_link_libraries(grk_packet_iter_row_skip_test ${GROK_CORE_NAME} spdlog::spdlog)
if(GRK_DATA_ROOT)
  add_test(NAME grk_packet_iter_row_skip_test
    COMMAND grk_packet_iter_row_skip_test
            ${GRK_DATA_ROOT}/input/nonregression/clusterfuzz-testcase-minimized-grk_decompress_fuzzer-6420654795325440)
  set_tests_properties(grk_packet_iter_row_skip_test PROPERTIES TIMEOUT 60)
  # OSS-Fuzz timeout: packet header parser walked every code block of a huge precinct per packet
  add_test(NAME grk_packet_header_tagtree_skip_test
    COMMAND grk_packet_iter_row_skip_test
            ${GRK_DATA_ROOT}/input/nonregression/clusterfuzz-testcase-minimized-grk_decompress_fuzzer-4727725403996160)
  set_tests_properties(grk_packet_header_tagtree_skip_test PROPERTIES TIMEOUT 60)
endif()

# Regression for an OSS-Fuzz timeout: a ~2-billion-column CPRL tile with a
# POC whose end layer is 0 made the packet iterator scan every x looking for
# a packet it could never yield. The test must RETURN; the TIMEOUT turns a
# regression hang into a failure.
add_executable(grk_packet_iter_empty_poc_test GrkPacketIterEmptyPocTest.cpp)
target_link_libraries(grk_packet_iter_empty_poc_test ${GROK_CORE_NAME} spdlog::spdlog)
if(GRK_DATA_ROOT)
  add_test(NAME grk_packet_iter_empty_poc_test
    COMMAND grk_packet_iter_empty_poc_test
            ${GRK_DATA_ROOT}/input/nonregression/clusterfuzz-testcase-minimized-grk_decompress_fuzzer-6042331325988864)
  set_tests_properties(grk_packet_iter_empty_poc_test PROPERTIES TIMEOUT 60)
  # OSS-Fuzz overflow: PCRL OPT index when res_e is 0
  add_test(NAME grk_packet_iter_pcrl_empty_res_test
    COMMAND grk_packet_iter_empty_poc_test
            ${GRK_DATA_ROOT}/input/nonregression/clusterfuzz-testcase-minimized-grk_decompress_fuzzer-6331592625422336)
  set_tests_properties(grk_packet_iter_pcrl_empty_res_test PROPERTIES TIMEOUT 60)
endif()

# OSS-Fuzz UBSan: HT lengthBits-1 shift when Lblock is 0
add_executable(grk_ht_packet_header_test GrkMercuryFuzzerTimeoutTest.cpp)
target_link_libraries(grk_ht_packet_header_test ${GROK_CORE_NAME} spdlog::spdlog)
if(GRK_DATA_ROOT)
  add_test(NAME grk_ht_packet_header_test
    COMMAND grk_ht_packet_header_test
            ${GRK_DATA_ROOT}/input/nonregression/clusterfuzz-testcase-minimized-grk_decompress_mercury_fuzzer-6513182047535104)
  set_tests_properties(grk_ht_packet_header_test PROPERTIES TIMEOUT 60)
endif()

# Regression for an OSS-Fuzz timeout: a 17 by 4-billion-row RPCL tile with
# component dy=1 made the packet iterator walk every other canvas row without
# ever yielding a packet. The hang only shows up on a memory stream. The test
# must RETURN; the TIMEOUT turns a regression hang into a failure.
add_executable(grk_packet_iter_tall_tile_test GrkPacketIterTallTileTest.cpp)
target_link_libraries(grk_packet_iter_tall_tile_test ${GROK_CORE_NAME} spdlog::spdlog)
if(GRK_DATA_ROOT)
  add_test(NAME grk_packet_iter_tall_tile_test
    COMMAND grk_packet_iter_tall_tile_test
            ${GRK_DATA_ROOT}/input/nonregression/clusterfuzz-testcase-minimized-grk_decompress_fuzzer-6015347287982080)
  set_tests_properties(grk_packet_iter_tall_tile_test PROPERTIES TIMEOUT 60)
endif()

# OSS-Fuzz timeout: block scheduler walked every code block of a 2^15 precinct for a 1024x1024 window
add_executable(grk_block_schedule_window_test GrkBlockScheduleWindowTest.cpp)
target_link_libraries(grk_block_schedule_window_test ${GROK_CORE_NAME} spdlog::spdlog)
if(GRK_DATA_ROOT)
  add_test(NAME grk_block_schedule_window_test
    COMMAND grk_block_schedule_window_test
            ${GRK_DATA_ROOT}/input/nonregression/clusterfuzz-testcase-minimized-grk_decompress_fuzzer-5391744544604160)
  set_tests_properties(grk_block_schedule_window_test PROPERTIES TIMEOUT 60)
endif()

# CIELab to sRGB conversion handed over its planes without setting owns_data
add_executable(grk_cielab_owns_data_test GrkCieLabOwnsDataTest.cpp)
target_link_libraries(grk_cielab_owns_data_test ${GROK_CORE_NAME} spdlog::spdlog)
if(GRK_DATA_ROOT)
  add_test(NAME grk_cielab_owns_data_test
    COMMAND grk_cielab_owns_data_test
            ${GRK_DATA_ROOT}/input/nonregression/issue559-eci-090-CIELab.jp2)
  add_test(NAME grk_cielab_eight_bit_test
    COMMAND grk_cielab_owns_data_test
            ${GRK_DATA_ROOT}/input/nonregression/issue559-eci-091-CIELab.jp2)
endif()

# the ICC profile name was reallocated on every postReadHeader call
add_executable(grk_icc_profile_name_test GrkIccProfileNameTest.cpp)
target_link_libraries(grk_icc_profile_name_test ${GROK_CORE_NAME} spdlog::spdlog)
if(GRK_DATA_ROOT)
  add_test(NAME grk_icc_profile_name_test
    COMMAND grk_icc_profile_name_test
            ${GRK_DATA_ROOT}/input/nonregression/basn6a08.jp2)
endif()

# lcms reads past the end of the gray buffer when an RGB ICC profile is applied to a one channel palette image
add_executable(grk_icc_palette_mismatch_test GrkIccPaletteMismatchTest.cpp)
target_link_libraries(grk_icc_palette_mismatch_test ${GROK_CORE_NAME} spdlog::spdlog)
if(GRK_DATA_ROOT)
  add_test(NAME grk_icc_palette_mismatch_test
    COMMAND grk_icc_palette_mismatch_test
            ${GRK_DATA_ROOT}/input/nonregression/icc_gray_rgb.jp2)
endif()

# Regression for an OSS-Fuzz out-of-memory: a stream declaring 58368 quality
# layers made T2 packet parsing create a block per code block in the precinct.
# The test fails if peak resident memory exceeds 1 GB.
add_executable(grk_packet_parser_oom_test GrkPacketParserOomTest.cpp)
target_link_libraries(grk_packet_parser_oom_test ${GROK_CORE_NAME} spdlog::spdlog)
if(WIN32)
  target_link_libraries(grk_packet_parser_oom_test psapi)
endif()
if(GRK_DATA_ROOT)
  add_test(NAME grk_packet_parser_oom_test
    COMMAND grk_packet_parser_oom_test
            ${GRK_DATA_ROOT}/input/nonregression/clusterfuzz-testcase-minimized-grk_decompress_fuzzer-6299706624638976)
  set_tests_properties(grk_packet_parser_oom_test PROPERTIES TIMEOUT 60)
endif()

# Regression for an OSS-Fuzz out-of-memory: a stream with PLT markers and a
# huge precinct grid treated missing PLT lengths as "no PLT" and created a
# precinct tag tree for every remaining packet. The test fails if peak
# resident memory exceeds 1 GB.
add_executable(grk_packet_length_exhaustion_test GrkPacketLengthExhaustionTest.cpp)
target_link_libraries(grk_packet_length_exhaustion_test ${GROK_CORE_NAME} spdlog::spdlog)
if(WIN32)
  target_link_libraries(grk_packet_length_exhaustion_test psapi)
endif()
if(GRK_DATA_ROOT)
  add_test(NAME grk_packet_length_exhaustion_test
    COMMAND grk_packet_length_exhaustion_test
            ${GRK_DATA_ROOT}/input/nonregression/clusterfuzz-testcase-minimized-grk_decompress_fuzzer-5365440688488448)
  set_tests_properties(grk_packet_length_exhaustion_test PROPERTIES TIMEOUT 60)
endif()

# OSS-Fuzz OOM: region decode allocated band and split buffers it never read
add_executable(grk_region_window_oom_test GrkRegionWindowOomTest.cpp)
target_link_libraries(grk_region_window_oom_test ${GROK_CORE_NAME} spdlog::spdlog)
if(WIN32)
  target_link_libraries(grk_region_window_oom_test psapi)
endif()
if(GRK_DATA_ROOT)
  add_test(NAME grk_region_window_oom_test
    COMMAND grk_region_window_oom_test
            ${GRK_DATA_ROOT}/input/nonregression/clusterfuzz-testcase-minimized-grk_decompress_fuzzer-6199551120441344)
  set_tests_properties(grk_region_window_oom_test PROPERTIES TIMEOUT 60)
endif()

add_executable(grk_single_tile_window_oom_test GrkSingleTileWindowOomTest.cpp)
target_link_libraries(grk_single_tile_window_oom_test ${GROK_CORE_NAME} spdlog::spdlog)
if(WIN32)
  target_link_libraries(grk_single_tile_window_oom_test psapi)
endif()
if(GRK_DATA_ROOT)
  add_test(NAME grk_single_tile_window_oom_test
    COMMAND grk_single_tile_window_oom_test
            ${GRK_DATA_ROOT}/input/nonregression/clusterfuzz-testcase-minimized-grk_decompress_fuzzer-6561996741607424)
  set_tests_properties(grk_single_tile_window_oom_test PROPERTIES TIMEOUT 60)
endif()

add_executable(grk_single_tile_window_tile_image_test GrkSingleTileWindowTileImageTest.cpp)
target_link_libraries(grk_single_tile_window_tile_image_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_single_tile_window_tile_image_test COMMAND grk_single_tile_window_tile_image_test)

add_executable(grk_reduced_window_edge_test GrkReducedWindowEdgeTest.cpp)
target_link_libraries(grk_reduced_window_edge_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_reduced_window_edge_test COMMAND grk_reduced_window_edge_test)

# Regression for an OSS-Fuzz out-of-memory: a stream declaring a canvas
# 0x2020ff20 samples wide made the mercury plan size its block-record tables
# from the declared geometry instead of the decode window.
# The test fails if peak resident memory exceeds 1 GB.
add_executable(grk_mercury_plan_oom_test GrkMercuryPlanOomTest.cpp)
target_link_libraries(grk_mercury_plan_oom_test ${GROK_CORE_NAME} spdlog::spdlog)
if(WIN32)
  target_link_libraries(grk_mercury_plan_oom_test psapi)
endif()
if(GRK_DATA_ROOT)
  add_test(NAME grk_mercury_plan_oom_test
    COMMAND grk_mercury_plan_oom_test
            ${GRK_DATA_ROOT}/input/nonregression/clusterfuzz-testcase-minimized-grk_decompress_mercury_fuzzer-6390098506350592)
  set_tests_properties(grk_mercury_plan_oom_test PROPERTIES TIMEOUT 60)
endif()

if(GRK_BUILD_MERCURY)
  add_executable(grk_mercury_window_block_storage_test GrkMercuryWindowBlockStorageTest.cpp)
  target_link_libraries(grk_mercury_window_block_storage_test ${GROK_CORE_NAME} spdlog::spdlog)
  add_test(NAME grk_mercury_window_block_storage_test
    COMMAND grk_mercury_window_block_storage_test
            ${CMAKE_CURRENT_SOURCE_DIR}/data/clusterfuzz-testcase-minimized-grk_decompress_mercury_fuzzer-4668610069725184)
  set_tests_properties(grk_mercury_window_block_storage_test PROPERTIES TIMEOUT 60)
endif()

# Regression for an OSS-Fuzz signed overflow in load_h_p0_53.
add_executable(grk_wavelet_53_overflow_test GrkWavelet53OverflowTest.cpp)
target_link_libraries(grk_wavelet_53_overflow_test ${GROK_CORE_NAME} spdlog::spdlog)
if(GRK_DATA_ROOT)
  add_test(NAME grk_wavelet_53_overflow_test
    COMMAND grk_wavelet_53_overflow_test
            ${GRK_DATA_ROOT}/input/nonregression/clusterfuzz-testcase-minimized-grk_decompress_mercury_fuzzer-6413516559679488)
  set_tests_properties(grk_wavelet_53_overflow_test PROPERTIES TIMEOUT 60)
endif()

# OSS-Fuzz OOM: empty subsampled component left a SIZ-width alloc
add_executable(grk_image_alloc_oom_test GrkImageAllocOomTest.cpp)
target_link_libraries(grk_image_alloc_oom_test ${GROK_CORE_NAME} spdlog::spdlog)
if(WIN32)
  target_link_libraries(grk_image_alloc_oom_test psapi)
endif()
add_test(NAME grk_image_alloc_oom_test COMMAND grk_image_alloc_oom_test)
set_tests_properties(grk_image_alloc_oom_test PROPERTIES TIMEOUT 60)

# OSS-Fuzz MSan: uninitialized partial 5/3 wavelet
add_executable(grk_sparse_canvas_test GrkSparseCanvasTest.cpp)
target_link_libraries(grk_sparse_canvas_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_sparse_canvas_test COMMAND grk_sparse_canvas_test)
set_tests_properties(grk_sparse_canvas_test PROPERTIES TIMEOUT 60)

# synthesizes its own codestreams, so it needs no GRK_DATA_ROOT
add_executable(grk_short_tile_round_trip_test GrkShortTileRoundTripTest.cpp)
target_link_libraries(grk_short_tile_round_trip_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_short_tile_round_trip_test COMMAND grk_short_tile_round_trip_test)

# window with no sample of a subsampled component across several tiles
add_executable(grk_empty_component_multi_tile_test GrkEmptyComponentMultiTileTest.cpp)
target_link_libraries(grk_empty_component_multi_tile_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_empty_component_multi_tile_test COMMAND grk_empty_component_multi_tile_test)

# window decodes with PLT skipping against the full decode, every progression order
add_executable(grk_plt_window_skip_test GrkPltWindowSkipTest.cpp)
target_link_libraries(grk_plt_window_skip_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_plt_window_skip_test COMMAND grk_plt_window_skip_test)

add_executable(grk_truncated_stream_test GrkTruncatedStreamTest.cpp)
target_link_libraries(grk_truncated_stream_test ${GROK_CORE_NAME} spdlog::spdlog)
if(GRK_DATA_ROOT)
  add_test(NAME grk_truncated_stream_test
    COMMAND grk_truncated_stream_test
            ${GRK_DATA_ROOT}/input/nonregression/multi_tile_truncated_rgb.jp2)
endif()

add_executable(grk_jp2_metadata_test grk_jp2_metadata_test.cpp GrkJP2MetadataTest.cpp)
target_link_libraries(grk_jp2_metadata_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_jp2_metadata_test COMMAND grk_jp2_metadata_test)

add_executable(grk_channel_definition_test GrkChannelDefinitionTest.cpp)
target_link_libraries(grk_channel_definition_test ${GROK_CORE_NAME})
foreach(test_case
    components_follow_associations
    alpha_type_moves_with_alpha_samples
    every_tile_follows_associations
    conflicting_types_are_rejected
    missing_channel_is_rejected
    shared_pair_warns_once_per_channel
    distinct_channels_are_read_in_time
    repeated_swaps_decode_in_time)
  add_test(NAME grk_channel_definition_${test_case}_test
    COMMAND grk_channel_definition_test ${test_case})
  set_tests_properties(grk_channel_definition_${test_case}_test PROPERTIES TIMEOUT 30)
endforeach()

add_executable(grk_mj2_test grk_mj2_test.cpp GrkMJ2Test.cpp)
target_link_libraries(grk_mj2_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_mj2_test COMMAND grk_mj2_test)

add_executable(grk_messenger_test grk_messenger_test.cpp GrkMessengerTest.cpp)
target_include_directories(grk_messenger_test PRIVATE
  ${GROK_SOURCE_DIR}/src/lib/codec/shared
)
target_link_libraries(grk_messenger_test Threads::Threads)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_libraries(grk_messenger_test rt)
endif()
add_test(NAME grk_messenger_test COMMAND grk_messenger_test)
set_tests_properties(grk_messenger_test PROPERTIES RESOURCE_LOCK shm_grok)

add_executable(grk_messenger_loopback grk_messenger_loopback.cpp)
target_include_directories(grk_messenger_loopback PRIVATE
  ${GROK_SOURCE_DIR}/src/lib/codec/shared
)
target_link_libraries(grk_messenger_loopback Threads::Threads)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_libraries(grk_messenger_loopback rt)
endif()
add_test(NAME grk_messenger_loopback COMMAND grk_messenger_loopback)
set_tests_properties(grk_messenger_loopback PROPERTIES RESOURCE_LOCK shm_grok)

add_executable(grk_shm_client_init_test GrkShmClientInitTest.cpp)
target_include_directories(grk_shm_client_init_test PRIVATE
  ${GROK_SOURCE_DIR}/src/lib/codec/shared
)
target_link_libraries(grk_shm_client_init_test Threads::Threads)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_libraries(grk_shm_client_init_test rt)
endif()
add_test(NAME grk_shm_client_init_test COMMAND grk_shm_client_init_test)
set_tests_properties(grk_shm_client_init_test PROPERTIES RESOURCE_LOCK shm_grok)

add_executable(grk_shm_batch_compress grk_shm_batch_compress.cpp)
target_include_directories(grk_shm_batch_compress PRIVATE
  ${GROK_SOURCE_DIR}/src/lib/codec/shared
)
target_link_libraries(grk_shm_batch_compress ${GROK_CORE_NAME} Threads::Threads)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_libraries(grk_shm_batch_compress rt)
endif()
add_test(NAME grk_shm_batch_compress
  COMMAND grk_shm_batch_compress $<TARGET_FILE:grk_compress>)
set_tests_properties(grk_shm_batch_compress PROPERTIES RESOURCE_LOCK shm_grok)

add_executable(grk_shm_batch_failure grk_shm_batch_failure.cpp)
target_include_directories(grk_shm_batch_failure PRIVATE
  ${GROK_SOURCE_DIR}/src/lib/codec/shared
)
target_link_libraries(grk_shm_batch_failure ${GROK_CORE_NAME} Threads::Threads)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_libraries(grk_shm_batch_failure rt)
endif()
add_test(NAME grk_shm_batch_compress_failure
  COMMAND grk_shm_batch_failure compress $<TARGET_FILE:grk_compress>)
add_test(NAME grk_shm_batch_decompress_failure
  COMMAND grk_shm_batch_failure decompress $<TARGET_FILE:grk_decompress>)
set_tests_properties(grk_shm_batch_compress_failure grk_shm_batch_decompress_failure
  PROPERTIES RESOURCE_LOCK shm_grok TIMEOUT 60)

add_executable(grk_shm_batch_decompress grk_shm_batch_decompress.cpp)
target_include_directories(grk_shm_batch_decompress PRIVATE
  ${GROK_SOURCE_DIR}/src/lib/codec/shared
)
target_link_libraries(grk_shm_batch_decompress ${GROK_CORE_NAME} Threads::Threads)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_libraries(grk_shm_batch_decompress rt)
endif()
add_test(NAME grk_shm_batch_decompress
  COMMAND grk_shm_batch_decompress $<TARGET_FILE:grk_decompress>)
set_tests_properties(grk_shm_batch_decompress PROPERTIES RESOURCE_LOCK shm_grok)

if(NOT GROK_HAVE_LIBPNG)
  message(WARNING "libpng is not available - running regression tests requires GRK_BUILD_LIBPNG enabled.")
endif()

# synthesizes its own codestream, so it needs no GRK_DATA_ROOT
add_executable(grk_region_decompress_test GrkRegionDecompressTest.cpp)
target_link_libraries(grk_region_decompress_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_region_decompress_test COMMAND grk_region_decompress_test)

add_executable(grk_initialize_plugin_path_test GrkInitializePluginPathTest.cpp)
target_link_libraries(grk_initialize_plugin_path_test ${GROK_CORE_NAME})
add_test(NAME grk_initialize_plugin_path_test COMMAND grk_initialize_plugin_path_test)

add_executable(grk_initialize_cycle_test GrkInitializeCycleTest.cpp)
target_link_libraries(grk_initialize_cycle_test ${GROK_CORE_NAME})
add_test(NAME grk_initialize_cycle_test COMMAND grk_initialize_cycle_test)

# synthesizes its own codestream, so it needs no GRK_DATA_ROOT
add_executable(grk_grey_to_rgb_region_reduce_test GrkGreyToRgbRegionReduceTest.cpp)
target_link_libraries(grk_grey_to_rgb_region_reduce_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_grey_to_rgb_region_reduce_test COMMAND grk_grey_to_rgb_region_reduce_test)

# synthesizes its own codestreams, so it needs no GRK_DATA_ROOT
add_executable(grk_force_rgb_geometry_test GrkForceRgbGeometryTest.cpp)
target_link_libraries(grk_force_rgb_geometry_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_force_rgb_geometry_test COMMAND grk_force_rgb_geometry_test)

# synthesizes its own codestreams, so it needs no GRK_DATA_ROOT
add_executable(grk_region_decompress_int16_test GrkRegionDecompressInt16Test.cpp)
target_link_libraries(grk_region_decompress_int16_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_region_decompress_int16_test COMMAND grk_region_decompress_int16_test)

# synthesizes its own codestreams, so it needs no GRK_DATA_ROOT
add_executable(grk_region_decompress_97_int16_test GrkRegionDecompress97Int16Test.cpp)
target_link_libraries(grk_region_decompress_97_int16_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_region_decompress_97_int16_test COMMAND grk_region_decompress_97_int16_test)

# synthesizes its own codestreams, so it needs no GRK_DATA_ROOT
add_executable(grk_region_decompress_ht_test GrkRegionDecompressHTTest.cpp)
target_link_libraries(grk_region_decompress_ht_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_region_decompress_ht_test COMMAND grk_region_decompress_ht_test)

# synthesizes its own codestreams, so it needs no GRK_DATA_ROOT
add_executable(grk_reduced_decompress_97_int16_test GrkReducedDecompress97Int16Test.cpp)
target_link_libraries(grk_reduced_decompress_97_int16_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_reduced_decompress_97_int16_test COMMAND grk_reduced_decompress_97_int16_test)

# synthesizes its own codestreams, so it needs no GRK_DATA_ROOT
add_executable(grk_window_change_decompress_test GrkWindowChangeDecompressTest.cpp)
target_link_libraries(grk_window_change_decompress_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_window_change_decompress_test COMMAND grk_window_change_decompress_test)

# synthesizes its own codestream, so it needs no GRK_DATA_ROOT
add_executable(grk_region_component_memory_test GrkRegionComponentMemoryTest.cpp)
target_link_libraries(grk_region_component_memory_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_region_component_memory_test COMMAND grk_region_component_memory_test)

add_subdirectory(conformance)
add_subdirectory(nonregression)

# output-side regression tests
add_executable(grk_incomplete_decode_test GrkIncompleteDecodeTest.cpp)
target_link_libraries(grk_incomplete_decode_test ${GROK_CODEC_NAME})
if(GRK_DATA_ROOT)
  # both codestreams stop before any tile row completes, so the tif never gets pixels
  add_test(NAME grk_incomplete_decode_issue363_test
    COMMAND grk_incomplete_decode_test
            ${GRK_DATA_ROOT}/input/nonregression/issue363-4740.jp2
            ${GRK_DATA_ROOT}/input/nonregression/foo.j2k)
  add_test(NAME grk_incomplete_decode_issue391_test
    COMMAND grk_incomplete_decode_test
            ${GRK_DATA_ROOT}/input/nonregression/issue391.jp2
            ${GRK_DATA_ROOT}/input/nonregression/foo.j2k)
endif()

add_executable(grk_truncated_resolution_test GrkTruncatedResolutionTest.cpp)
target_link_libraries(grk_truncated_resolution_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_truncated_resolution_test COMMAND grk_truncated_resolution_test)

add_executable(grk_mixed_wavelet_mct_test GrkMixedWaveletMctTest.cpp)
target_link_libraries(grk_mixed_wavelet_mct_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_mixed_wavelet_mct_test COMMAND grk_mixed_wavelet_mct_test)

add_executable(grk_differential_layers_test GrkDifferentialLayersTest.cpp)
target_link_libraries(grk_differential_layers_test ${GROK_CORE_NAME} spdlog::spdlog)
if(GRK_DATA_ROOT)
  # TERMALL: every coding pass is its own segment
  add_test(NAME grk_differential_layers_p0_04_test
    COMMAND grk_differential_layers_test
            ${GRK_DATA_ROOT}/input/conformance/p0_04.j2k)
endif()

add_executable(grk_subsampled_tiff_readback_test GrkSubsampledTiffReadbackTest.cpp)
target_link_libraries(grk_subsampled_tiff_readback_test ${GROK_CODEC_NAME})
if(GRK_DATA_ROOT)
  # 10 bit 4:2:2, where a clump sample no longer fits in one byte
  add_test(NAME grk_subsampled_tiff_readback_issue142_test
    COMMAND grk_subsampled_tiff_readback_test
            ${GRK_DATA_ROOT}/input/nonregression/issue142.j2k)
  # 8 bit 4:2:0, where clump samples stay byte aligned
  add_test(NAME grk_subsampled_tiff_readback_ycc420_test
    COMMAND grk_subsampled_tiff_readback_test
            ${GRK_DATA_ROOT}/input/nonregression/issue411-ycc420.jp2)
endif()

add_executable(grk_tiff_many_samples_test GrkTiffManySamplesTest.cpp)
target_link_libraries(grk_tiff_many_samples_test ${GROK_CODEC_NAME} ${GROK_CORE_NAME})
add_test(NAME grk_tiff_many_samples_test COMMAND grk_tiff_many_samples_test)

add_executable(grk_tiff_ycc_strip_layout_test GrkTiffYccStripLayoutTest.cpp)
target_link_libraries(grk_tiff_ycc_strip_layout_test ${GROK_CODEC_NAME} ${GROK_CORE_NAME})
add_test(NAME grk_tiff_ycc_strip_layout_test COMMAND grk_tiff_ycc_strip_layout_test)

add_executable(grk_tiff_wide_row_test GrkTiffWideRowTest.cpp)
target_link_libraries(grk_tiff_wide_row_test ${GROK_CODEC_NAME})
add_test(NAME grk_tiff_wide_row_test COMMAND grk_tiff_wide_row_test)
# reads a 2^28 sample row, about 3 GB
set_tests_properties(grk_tiff_wide_row_test PROPERTIES RUN_SERIAL TRUE)

add_executable(grk_tiff_short_strip_test GrkTiffShortStripTest.cpp)
target_link_libraries(grk_tiff_short_strip_test ${GROK_CODEC_NAME})
add_test(NAME grk_tiff_short_strip_test COMMAND grk_tiff_short_strip_test)

add_executable(grk_pbm_ascii_excess_pixels_test GrkPbmAsciiExcessPixelsTest.cpp)
target_link_libraries(grk_pbm_ascii_excess_pixels_test ${GROK_CODEC_NAME} ${GROK_CORE_NAME})
add_test(NAME grk_pbm_ascii_excess_pixels_test COMMAND grk_pbm_ascii_excess_pixels_test)

add_executable(grk_pnm_strip_read_test GrkPnmStripReadTest.cpp)
target_link_libraries(grk_pnm_strip_read_test ${GROK_CODEC_NAME} ${GROK_CORE_NAME})
add_test(NAME grk_pnm_strip_read_test COMMAND grk_pnm_strip_read_test)

if(GROK_HAVE_LIBJPEG)
  add_executable(grk_jpeg_strip_read_test GrkJpegStripReadTest.cpp)
  target_include_directories(grk_jpeg_strip_read_test PRIVATE ${JPEG_INCLUDE_DIRS})
  target_link_libraries(grk_jpeg_strip_read_test ${GROK_CODEC_NAME} ${GROK_CORE_NAME}
                        ${JPEG_LIBNAME})
  add_test(NAME grk_jpeg_strip_read_test COMMAND grk_jpeg_strip_read_test)
  if(GRK_BUILD_MERCURY)
    add_test(NAME grk_jpeg_band_write_test
      COMMAND ${CMAKE_COMMAND}
        -DCOMPRESS=$<TARGET_FILE:grk_compress>
        -DDECOMPRESS=$<TARGET_FILE:grk_decompress>
        -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/jpeg_band_write
        -P ${CMAKE_CURRENT_SOURCE_DIR}/GrkJpegBandWriteTest.cmake)
    set_tests_properties(grk_jpeg_band_write_test PROPERTIES TIMEOUT 60)
  endif()
endif()

add_executable(grk_pgx_strip_read_test GrkPgxStripReadTest.cpp)
target_link_libraries(grk_pgx_strip_read_test ${GROK_CODEC_NAME} ${GROK_CORE_NAME})
add_test(NAME grk_pgx_strip_read_test COMMAND grk_pgx_strip_read_test)

add_executable(grk_raw_strip_read_test GrkRawStripReadTest.cpp)
target_link_libraries(grk_raw_strip_read_test ${GROK_CODEC_NAME} ${GROK_CORE_NAME})
add_test(NAME grk_raw_strip_read_test COMMAND grk_raw_strip_read_test)

if(GROK_HAVE_LIBPNG)
  add_executable(grk_png_strip_read_test GrkPngStripReadTest.cpp)
  target_include_directories(grk_png_strip_read_test PRIVATE ${PNG_INCLUDE_DIRNAME})
  target_link_libraries(grk_png_strip_read_test ${GROK_CODEC_NAME} ${GROK_CORE_NAME} ${PNG_LIBNAME})
  add_test(NAME grk_png_strip_read_test COMMAND grk_png_strip_read_test)
endif()

add_executable(grk_bmp_row_order_test GrkBmpRowOrderTest.cpp)
target_link_libraries(grk_bmp_row_order_test ${GROK_CODEC_NAME} ${GROK_CORE_NAME})
add_test(NAME grk_bmp_row_order_test COMMAND grk_bmp_row_order_test)

add_executable(grk_bmp_1bit_row_overrun_test GrkBmp1BitRowOverrunTest.cpp)
target_link_libraries(grk_bmp_1bit_row_overrun_test ${GROK_CODEC_NAME} ${GROK_CORE_NAME})
add_test(NAME grk_bmp_1bit_row_overrun_test COMMAND grk_bmp_1bit_row_overrun_test)

add_executable(grk_image_wide_rate_test GrkImageWideRateTest.cpp)
target_link_libraries(grk_image_wide_rate_test ${GROK_CODEC_NAME})
add_test(NAME grk_image_wide_rate_test COMMAND grk_image_wide_rate_test)

add_executable(grk_quality_target_test GrkQualityTargetTest.cpp)
target_link_libraries(grk_quality_target_test ${GROK_CODEC_NAME})
add_test(NAME grk_quality_target_test COMMAND grk_quality_target_test)

add_executable(grk_pgx_image_offset_test GrkPgxImageOffsetTest.cpp)
target_link_libraries(grk_pgx_image_offset_test ${GROK_CODEC_NAME} ${GROK_CORE_NAME})
add_test(NAME grk_pgx_image_offset_test COMMAND grk_pgx_image_offset_test)

# synthesizes its own images, so it needs no GRK_DATA_ROOT
add_executable(grk_degenerate_97_test GrkDegenerate97Test.cpp)
target_link_libraries(grk_degenerate_97_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_degenerate_97_test COMMAND grk_degenerate_97_test)

# synthesizes its own images, so it needs no GRK_DATA_ROOT
add_executable(grk_irreversible_lifting_test GrkIrreversibleLiftingTest.cpp)
target_link_libraries(grk_irreversible_lifting_test ${GROK_CORE_NAME})
add_test(NAME grk_irreversible_lifting_test COMMAND grk_irreversible_lifting_test)

add_executable(grk_rate_allocation_test GrkRateAllocationTest.cpp)
target_link_libraries(grk_rate_allocation_test ${GROK_CORE_NAME})
add_test(NAME grk_rate_allocation_test COMMAND grk_rate_allocation_test)

# synthesizes its own image, so it needs no GRK_DATA_ROOT
add_executable(grk_layer_rate_target_test GrkLayerRateTargetTest.cpp)
target_link_libraries(grk_layer_rate_target_test ${GROK_CORE_NAME})
add_test(NAME grk_layer_rate_target_test COMMAND grk_layer_rate_target_test)

# synthesizes its own image, so it needs no GRK_DATA_ROOT
add_executable(grk_icc_rate_control_test GrkIccRateControlTest.cpp)
target_link_libraries(grk_icc_rate_control_test ${GROK_CORE_NAME})
add_test(NAME grk_icc_rate_control_test COMMAND grk_icc_rate_control_test)

# synthesizes its own codestream, so it needs no GRK_DATA_ROOT
add_executable(grk_ht_band_bit_planes_test GrkHTBandBitPlanesTest.cpp)
target_link_libraries(grk_ht_band_bit_planes_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_ht_band_bit_planes_test COMMAND grk_ht_band_bit_planes_test)

# embeds its own codestream, so it needs no GRK_DATA_ROOT
add_executable(grk_ht_sets_test GrkHTSetsTest.cpp)
target_link_libraries(grk_ht_sets_test ${GROK_CORE_NAME})
add_test(NAME grk_ht_sets_test COMMAND grk_ht_sets_test)

# synthesizes its own image, so it needs no GRK_DATA_ROOT
add_executable(grk_flat_image_rate_control_test GrkFlatImageRateControlTest.cpp)
target_link_libraries(grk_flat_image_rate_control_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_flat_image_rate_control_test COMMAND grk_flat_image_rate_control_test)

add_executable(grk_compress_fuzzer_resource_test
  GrkCompressFuzzerResourceTest.cpp
  fuzzers/grk_compress_fuzzer.cpp)
target_link_libraries(grk_compress_fuzzer_resource_test ${GROK_CORE_NAME})
if(WIN32)
  target_link_libraries(grk_compress_fuzzer_resource_test psapi)
endif()
if(GRK_DATA_ROOT)
  add_test(NAME grk_compress_fuzzer_resource_test
    COMMAND grk_compress_fuzzer_resource_test
            ${GRK_DATA_ROOT}/input/nonregression/clusterfuzz-testcase-minimized-grk_compress_fuzzer-6079638988980224)
  set_tests_properties(grk_compress_fuzzer_resource_test PROPERTIES TIMEOUT 30)
endif()

add_executable(grk_qfactor_test GrkQfactorTest.cpp)
target_link_libraries(grk_qfactor_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_qfactor_test COMMAND grk_qfactor_test)

# synthesizes its own image, so it needs no GRK_DATA_ROOT
add_executable(grk_decode_range_test GrkDecodeRangeTest.cpp)
target_link_libraries(grk_decode_range_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_decode_range_test COMMAND grk_decode_range_test)

# synthesizes its own image, so it needs no GRK_DATA_ROOT
add_executable(grk_int32_reversible_53_test GrkInt32Reversible53Test.cpp)
target_link_libraries(grk_int32_reversible_53_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_int32_reversible_53_test COMMAND grk_int32_reversible_53_test)

# synthesizes its own codestreams, so it needs no GRK_DATA_ROOT
add_executable(grk_int16_horizontal_53_width_test GrkInt16Horizontal53WidthTest.cpp)
target_link_libraries(grk_int16_horizontal_53_width_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_int16_horizontal_53_width_test COMMAND grk_int16_horizontal_53_width_test)

add_executable(grk_int16_rct_12bit_test GrkInt16Rct12BitTest.cpp)
target_link_libraries(grk_int16_rct_12bit_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_int16_rct_12bit_test COMMAND grk_int16_rct_12bit_test)

add_executable(grk_double_decompress_test GrkDoubleDecompressTest.cpp)
target_link_libraries(grk_double_decompress_test ${GROK_CORE_NAME} spdlog::spdlog)
add_test(NAME grk_double_decompress_test COMMAND grk_double_decompress_test ${GRK_DATA_ROOT})
set_tests_properties(grk_double_decompress_test PROPERTIES TIMEOUT 60)

# synthesizes its own images, so it needs no GRK_DATA_ROOT
add_executable(grk_compare_images_test GrkCompareImagesTest.cpp)
target_link_libraries(grk_compare_images_test ${GROK_CODEC_NAME})
add_test(NAME grk_compare_images_test
  COMMAND grk_compare_images_test ${CMAKE_CURRENT_BINARY_DIR}/Temporary)

# a network stream builds its fetcher before the path is known to be usable
if(GRK_ENABLE_LIBCURL AND GRK_HAVE_LIBCURL AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(grk_fetch_stream_leak_test GrkFetchStreamLeakTest.cpp)
  target_link_libraries(grk_fetch_stream_leak_test ${GROK_CORE_NAME} spdlog::spdlog)
  add_test(NAME grk_fetch_stream_leak_test COMMAND grk_fetch_stream_leak_test)

  add_executable(grk_s3_request_test GrkS3RequestTest.cpp)
  target_link_libraries(grk_s3_request_test ${GROK_CORE_NAME} spdlog::spdlog)
  add_test(NAME grk_s3_request_test COMMAND grk_s3_request_test)

  add_executable(grk_s3_credential_expiration_test GrkS3CredentialExpirationTest.cpp)
  target_link_libraries(grk_s3_credential_expiration_test ${GROK_CORE_NAME} spdlog::spdlog)
  add_test(NAME grk_s3_credential_expiration_test COMMAND grk_s3_credential_expiration_test)
endif()

# ycbcr at 1,1 subsampling stores plain interleaved triples rather than clumps, and needs
# a jp2 intermediate because a raw codestream cannot record the colour space
if(GRK_DATA_ROOT)
  add_test(NAME grk_nonsubsampled_ycbcr_tiff_readback_ycc444_test
    COMMAND grk_subsampled_tiff_readback_test
            ${GRK_DATA_ROOT}/input/nonregression/issue411-ycc444.jp2 jp2)
  add_test(NAME grk_nonsubsampled_ycbcr_tiff_readback_esycc_test
    COMMAND grk_subsampled_tiff_readback_test
            ${GRK_DATA_ROOT}/input/nonregression/issue236-ESYCC-CDEF.jp2 jp2)

  # tiff cannot record eYCC apart from rec.601 sYCC, so the writer has to say so.
  # GRK_DEBUG=2 lifts the log level from errors to warnings
  add_test(NAME grk_eycc_tiff_warning_test
    COMMAND grk_decompress
            -i ${GRK_DATA_ROOT}/input/nonregression/issue236-ESYCC-CDEF.jp2
            -o ${CMAKE_CURRENT_BINARY_DIR}/eycc_tiff_warning.tif)
  set_tests_properties(grk_eycc_tiff_warning_test PROPERTIES
    ENVIRONMENT "GRK_DEBUG=2"
    PASS_REGULAR_EXPRESSION "eYCC is recorded as rec.601 YCbCr")

  # a window with no samples in one component reaches the pgx writer with null data
  add_test(NAME grk_pgx_empty_component_test
    COMMAND grk_decompress
            -i ${GRK_DATA_ROOT}/input/nonregression/empty-subsampled-component-window
            -o ${CMAKE_CURRENT_BINARY_DIR}/empty_component.pgx -d 0,0,1024,1024)
  set_tests_properties(grk_pgx_empty_component_test PROPERTIES
    PASS_REGULAR_EXPRESSION "has no data")
endif()

# needs page sized files, and its mmap interposer calls SYS_mmap with six
# arguments, which only 64-bit Linux takes
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SIZEOF_VOID_P EQUAL 8)
  add_executable(grk_mapped_offset_test GrkMappedOffsetTest.cpp)
  target_link_libraries(grk_mapped_offset_test ${GROK_CORE_NAME} spdlog::spdlog)
  add_test(NAME grk_mapped_offset_test COMMAND grk_mapped_offset_test)
endif()

# serves range requests from the loopback address, so it needs no object store.
# it redefines two curl symbols to count them, which collides with a libcurl
# linked statically into the test, so it needs the shared grok library
if(GRK_ENABLE_LIBCURL AND GRK_HAVE_LIBCURL AND BUILD_SHARED_LIBS AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(grk_fetch_header_leak_test GrkFetchHeaderLeakTest.cpp)
  target_link_libraries(grk_fetch_header_leak_test ${GROK_CORE_NAME} spdlog::spdlog)
  add_test(NAME grk_fetch_header_leak_test COMMAND grk_fetch_header_leak_test)

  add_executable(grk_fetch_shutdown_leak_test GrkFetchShutdownLeakTest.cpp)
  target_link_libraries(grk_fetch_shutdown_leak_test ${GROK_CORE_NAME} spdlog::spdlog)
  add_test(NAME grk_fetch_shutdown_leak_test COMMAND grk_fetch_shutdown_leak_test)

  # freezes the fetch worker one curl call short of prepareAuthHeaders, then
  # drops the codec, to catch the pure virtual dispatch during destruction
  add_executable(grk_fetch_pure_virtual_test GrkFetchPureVirtualTest.cpp)
  target_link_libraries(grk_fetch_pure_virtual_test ${GROK_CORE_NAME} spdlog::spdlog)
  add_test(NAME grk_fetch_pure_virtual_test COMMAND grk_fetch_pure_virtual_test)
  set_tests_properties(grk_fetch_pure_virtual_test PROPERTIES TIMEOUT 90)
endif()

# five windows per file, each decoded asynchronously and waited on swath by swath
if(GRK_DATA_ROOT)
  # single tile, tile grid on the image origin
  add_test(NAME j2k_multi_region_p0_01
    COMMAND j2k_multi_region_decompress ${GRK_DATA_ROOT}/input/conformance/p0_01.j2k)
  # 2x2 tiles
  add_test(NAME j2k_multi_region_p0_03
    COMMAND j2k_multi_region_decompress ${GRK_DATA_ROOT}/input/conformance/p0_03.j2k)
  # 8x8 tiles, so a window covers several tile rows
  add_test(NAME j2k_multi_region_p1_04
    COMMAND j2k_multi_region_decompress ${GRK_DATA_ROOT}/input/conformance/p1_04.j2k)
  # single tile whose grid starts left of and above the image origin
  add_test(NAME j2k_multi_region_p1_01
    COMMAND j2k_multi_region_decompress ${GRK_DATA_ROOT}/input/conformance/p1_01.j2k)
  # 5x3 tiles, grid origin left of and above the image origin: the grid has more
  # columns and rows than the image area alone accounts for
  add_test(NAME j2k_multi_region_b1_mono
    COMMAND j2k_multi_region_decompress ${GRK_DATA_ROOT}/input/conformance/b1_mono.j2c)
  # 5x5 tiles, image origin inside the first tile
  add_test(NAME j2k_multi_region_b2_mono
    COMMAND j2k_multi_region_decompress ${GRK_DATA_ROOT}/input/conformance/b2_mono.j2c)
endif()

add_executable(grk_subsampled_strip_geometry_test GrkSubsampledStripGeometryTest.cpp)
target_link_libraries(grk_subsampled_strip_geometry_test ${GROK_CODEC_NAME})
if(GRK_DATA_ROOT)
  # 3906x2602 4:2:0, where the strip height lands on an odd number of rows
  add_test(NAME grk_subsampled_strip_geometry_zoo1_test
    COMMAND grk_subsampled_strip_geometry_test
            ${GRK_DATA_ROOT}/input/conformance/zoo1.jp2)
endif()

add_executable(grk_incremental_band_write_test GrkIncrementalBandWriteTest.cpp)
target_link_libraries(grk_incremental_band_write_test ${GROK_CODEC_NAME})
if(GRK_DATA_ROOT)
  # tile 0 carries a second tile part after every other tile, so its row finishes last
  add_test(NAME grk_incremental_band_write_p0_07_test
    COMMAND grk_incremental_band_write_test
            ${GRK_DATA_ROOT}/input/conformance/p0_07.j2k
            0,0,2048,2048)
  set_tests_properties(grk_incremental_band_write_p0_07_test PROPERTIES TIMEOUT 300)
endif()

add_executable(grk_async_swath_decompress_test GrkAsyncSwathDecompressTest.cpp)
target_link_libraries(grk_async_swath_decompress_test ${GROK_CORE_NAME})
if(GRK_DATA_ROOT)
  # tile 0 carries a second tile part after every other tile, so its row finishes last
  add_test(NAME grk_async_swath_decompress_p0_07_test
    COMMAND grk_async_swath_decompress_test
            ${GRK_DATA_ROOT}/input/conformance/p0_07.j2k)
  set_tests_properties(grk_async_swath_decompress_p0_07_test PROPERTIES TIMEOUT 300)
endif()

add_executable(grk_async_swath_backlog_test GrkAsyncSwathBacklogTest.cpp)
target_link_libraries(grk_async_swath_backlog_test ${GROK_CORE_NAME})
add_test(NAME grk_async_swath_backlog_test COMMAND grk_async_swath_backlog_test)
set_tests_properties(grk_async_swath_backlog_test PROPERTIES TIMEOUT 60)

add_executable(grk_swath_wait_across_tile_rows_test GrkSwathWaitAcrossTileRowsTest.cpp)
target_link_libraries(grk_swath_wait_across_tile_rows_test ${GROK_CORE_NAME})
add_test(NAME grk_swath_wait_across_tile_rows_test COMMAND grk_swath_wait_across_tile_rows_test)
set_tests_properties(grk_swath_wait_across_tile_rows_test PROPERTIES TIMEOUT 120)

# GrkPerfBench.cpp uses pread and getrusage
if(UNIX)
  add_executable(grk_perf_bench GrkPerfBench.cpp)
  target_link_libraries(grk_perf_bench ${GROK_CORE_NAME})
endif()

add_executable(grk_tlm_segments_test GrkTlmSegmentsTest.cpp)
target_link_libraries(grk_tlm_segments_test ${GROK_CORE_NAME})
add_test(NAME grk_tlm_segments_test COMMAND grk_tlm_segments_test)
set_tests_properties(grk_tlm_segments_test PROPERTIES TIMEOUT 120)

add_executable(grk_plm_segment_length_test GrkPlmSegmentLengthTest.cpp)
target_link_libraries(grk_plm_segment_length_test ${GROK_CORE_NAME})
add_test(NAME grk_plm_segment_length_test COMMAND grk_plm_segment_length_test)
set_tests_properties(grk_plm_segment_length_test PROPERTIES TIMEOUT 60)

add_executable(grk_transcode_packets_test GrkTranscodePacketsTest.cpp)
target_link_libraries(grk_transcode_packets_test ${GROK_CORE_NAME})
add_test(NAME grk_transcode_packets_test COMMAND grk_transcode_packets_test)
# mercury rounds lossy samples differently from classic
set_tests_properties(grk_transcode_packets_test PROPERTIES TIMEOUT 120 ENVIRONMENT GRK_MERCURY=0)
if(GRK_DATA_ROOT)
  set(GRK_CONFORMANCE_DIR ${GRK_DATA_ROOT}/input/conformance)
  add_test(NAME grk_transcode_packets_conformance_test
    COMMAND grk_transcode_packets_test ${GRK_CONFORMANCE_DIR}/g1_colr.j2c
      ${GRK_CONFORMANCE_DIR}/g4_colr.j2c ${GRK_CONFORMANCE_DIR}/p1_06.j2k
      ${GRK_CONFORMANCE_DIR}/f1_mono.j2c ${GRK_CONFORMANCE_DIR}/p0_13.j2k
      ${GRK_CONFORMANCE_DIR}/p0_02.j2k ${GRK_CONFORMANCE_DIR}/b3_mono.j2c
      ${GRK_CONFORMANCE_DIR}/ds0_hm_06_b11.j2k ${GRK_CONFORMANCE_DIR}/p1_02.j2k
      ${GRK_CONFORMANCE_DIR}/p1_04.j2k)
  set_tests_properties(grk_transcode_packets_conformance_test PROPERTIES TIMEOUT 300
    ENVIRONMENT GRK_MERCURY=0)
endif()

add_executable(grk_callback_stream_test GrkCallbackStreamTest.cpp)
target_link_libraries(grk_callback_stream_test ${GROK_CORE_NAME})
add_test(NAME grk_callback_stream_test COMMAND grk_callback_stream_test)
set_tests_properties(grk_callback_stream_test PROPERTIES TIMEOUT 120)
if(GRK_BUILD_MERCURY)
  add_test(NAME grk_callback_stream_mercury_test COMMAND grk_callback_stream_test mercury)
  set_tests_properties(grk_callback_stream_mercury_test PROPERTIES TIMEOUT 120)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(grk_single_thread_test GrkSingleThreadTest.cpp thread_creation_counter.c)
  # shared libraries resolve pthread_create to the test's definition only if it is exported
  set_target_properties(grk_single_thread_test PROPERTIES ENABLE_EXPORTS ON)
  target_link_libraries(grk_single_thread_test ${GROK_CORE_NAME} ${CMAKE_DL_LIBS})
  add_test(NAME grk_single_thread_test COMMAND grk_single_thread_test)
endif()
