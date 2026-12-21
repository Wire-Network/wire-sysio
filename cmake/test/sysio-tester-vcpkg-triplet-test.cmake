# Generates SysioTester.cmake from its template for a vcpkg triplet other than the platform default, and configures a
# project that includes it. SysioTester must find Boost under <prefix>/vcpkg_installed/<that triplet>.
if(NOT WORK_DIR OR NOT TEMPLATE OR NOT BOOST_VERSION OR NOT CXX)
   message(FATAL_ERROR "WORK_DIR, TEMPLATE, BOOST_VERSION, and CXX are required")
endif()
if(NOT GENERATOR)
   set(GENERATOR Ninja)
endif()
set(triplet x64-linux-release)
set(probe "SysioTester loaded Boost from the ${triplet} vcpkg prefix")

file(REMOVE_RECURSE "${WORK_DIR}")
set(VCPKG_TARGET_TRIPLET ${triplet})
configure_file("${TEMPLATE}" "${WORK_DIR}/sdk/lib/cmake/sysio/SysioTester.cmake" @ONLY)

# The stub ends the configure as soon as SysioTester loads it, so the probe needs no Sysio libraries.
set(stub_dir "${WORK_DIR}/sdk/vcpkg_installed/${triplet}/lib/cmake/Boost-${BOOST_VERSION}")
file(WRITE "${stub_dir}/BoostConfig.cmake" "message(FATAL_ERROR \"${probe}\")\n")
file(WRITE "${stub_dir}/BoostConfigVersion.cmake" "
set(PACKAGE_VERSION ${BOOST_VERSION})
set(PACKAGE_VERSION_EXACT TRUE)
set(PACKAGE_VERSION_COMPATIBLE TRUE)
")
file(WRITE "${WORK_DIR}/consumer/CMakeLists.txt" "
cmake_minimum_required(VERSION 3.15)
project(sysio_tester_vcpkg_triplet_probe CXX)
include(\"${WORK_DIR}/sdk/lib/cmake/sysio/SysioTester.cmake\")
")

# Package lookups are rooted in the sdk tree, so no Boost from the environment or the system is considered.
execute_process(
   COMMAND "${CMAKE_COMMAND}" -S "${WORK_DIR}/consumer" -B "${WORK_DIR}/consumer/build" -G "${GENERATOR}"
           "-DCMAKE_CXX_COMPILER=${CXX}" -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF
           "-DCMAKE_FIND_ROOT_PATH=${WORK_DIR}/sdk" -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY
   RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
# CMake wraps its error text, so whitespace runs are collapsed before matching.
string(REGEX REPLACE "[ \t\r\n]+" " " flat "${output}")
string(FIND "${flat}" "${probe}" loaded)
if(loaded EQUAL -1)
   message(FATAL_ERROR "SysioTester did not find Boost under vcpkg_installed/${triplet}:\n${output}")
endif()
message(STATUS "${probe}")
