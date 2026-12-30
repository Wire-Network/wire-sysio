# Like reenter_deposit, the regression consumes committed artifacts under the source tree.
if(BUILD_SYSTEM_CONTRACTS)
    add_contract(reenter_crank reenter_crank reenter_crank.cpp)
endif()
