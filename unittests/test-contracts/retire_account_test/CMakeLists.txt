# Keep a reproducible contract fixture available to builds without CDT.
if(BUILD_TEST_CONTRACTS)
   add_contract(retire_account_test retire_account_test retire_account_test.cpp)
else()
   configure_file(retire_account_test.wasm retire_account_test.wasm COPYONLY)
   configure_file(retire_account_test.abi retire_account_test.abi COPYONLY)
endif()
