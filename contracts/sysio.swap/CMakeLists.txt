bootstrap_contract(sysio.swap)
if(BUILD_SYSTEM_CONTRACTS)
   add_contract(sysio.swap sysio.swap sysio.swap.cpp token_functions.cpp)
   target_include_directories(sysio.swap
      PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
             $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../sysio.opp.common/include>
             $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../sysio.andon/include>
             $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../sysio.liq/include>
             $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../sysio.synd/include>
             $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../sysio.chains/include>
             $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../sysio.authex/include>
             $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/../../libraries/opp/generated-cdt>
             $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../../libraries/libfc-lite/include>)
endif()
