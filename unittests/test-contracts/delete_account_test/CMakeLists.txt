# Keep a reproducible contract fixture available to builds without CDT.
if(BUILD_TEST_CONTRACTS)
   add_contract(delete_account_test delete_account_test delete_account_test.cpp)
else()
   configure_file(delete_account_test.wasm delete_account_test.wasm COPYONLY)
   configure_file(delete_account_test.abi delete_account_test.abi COPYONLY)
endif()
