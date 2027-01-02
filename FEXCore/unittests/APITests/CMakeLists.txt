file(GLOB_RECURSE TESTS CONFIGURE_DEPENDS *.cpp)
if (NOT ENABLE_VIXL_SIMULATOR)
  # Runs AArch64 code with a guest's registers in it
  list(FILTER TESTS EXCLUDE REGEX "/NativeLeaf\\.cpp$")
endif()

# FEXCore for LookupCache.cpp, which needs a real context
set(LIBS fmt::fmt vixl::vixl Catch2::Catch2WithMain FEXCore FEXCore_Base JemallocLibs)
foreach(TEST ${TESTS})
  get_filename_component(TEST_NAME ${TEST} NAME_WLE)
  add_executable(FEXCore_Tests_${TEST_NAME} ${TEST})

  target_link_libraries(FEXCore_Tests_${TEST_NAME} PRIVATE ${LIBS})
  target_include_directories(FEXCore_Tests_${TEST_NAME} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../../Source/")
  if (TEST_NAME MATCHES "^(FoldCFGDispatch|NativeLeaf)$")
    # They build Source/Windows/Common/InvalidationTracker.cpp for the host
    target_include_directories(FEXCore_Tests_${TEST_NAME} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/FakeNT")
  endif()
  if (TEST_NAME STREQUAL "CodegenSwitches")
    # For FetchHostFeatures
    target_link_libraries(FEXCore_Tests_${TEST_NAME} PRIVATE Common)
  endif()
  if (TEST_NAME STREQUAL "NativeLeaf")
    # The simulator runs the bodies of the ARM64EC build, so they are assembled for AArch64 whatever the host is
    set(LEAVES "${CMAKE_SOURCE_DIR}/Source/Windows/ARM64EC/NativeLeaves.S")
    set(LEAVES_OBJECT "${CMAKE_CURRENT_BINARY_DIR}/NativeLeaves.o")
    add_custom_command(OUTPUT "${LEAVES_OBJECT}"
      COMMAND "${CMAKE_C_COMPILER}" --target=aarch64-linux-gnu -march=armv8-a+crc -c "${LEAVES}" -o "${LEAVES_OBJECT}"
      DEPENDS "${LEAVES}")
    target_sources(FEXCore_Tests_${TEST_NAME} PRIVATE "${LEAVES_OBJECT}")
    set_source_files_properties("${LEAVES_OBJECT}" PROPERTIES EXTERNAL_OBJECT OFF HEADER_FILE_ONLY ON)
    target_compile_definitions(FEXCore_Tests_${TEST_NAME} PRIVATE NATIVE_LEAVES_OBJECT="${LEAVES_OBJECT}")
  endif()
  target_compile_options(FEXCore_Tests_${TEST_NAME} PRIVATE ${FEX_TUNE_COMPILE_FLAGS})

  set_target_properties(FEXCore_Tests_${TEST_NAME} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/FEXCore_Tests")
  catch_discover_tests(FEXCore_Tests_${TEST_NAME} TEST_SUFFIX ".${TEST_NAME}.FEXCore_Tests")
endforeach()

add_custom_target(fexcore_apitests
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/"
  USES_TERMINAL
  COMMAND "ctest" "--output-on-failure" "--timeout" "302" ${TEST_JOB_FLAG} "-R" "\.*.FEXCore_Tests$$")

