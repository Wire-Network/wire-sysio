file(GLOB UNIT_TESTS CONFIGURE_DEPENDS "*.cpp")
add_executable( chainbase_test ${UNIT_TESTS}  )
target_link_libraries( chainbase_test  chainbase Boost::unit_test_framework ${PLATFORM_SPECIFIC_LIBS} )
# Default parent for databases in map modes that refuse tmpfs, which the system temp directory may be;
# CHAINBASE_TEST_DISK_DIR overrides it at run time (temp_directory.hpp).
target_compile_definitions( chainbase_test PRIVATE CHAINBASE_TEST_DISK_TEMP_ROOT="${CMAKE_CURRENT_BINARY_DIR}" )

add_test(chainbase_test chainbase_test)
