#include <sysio/chain/webassembly/common.hpp>

#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
   #include <sysio/chain/webassembly/sys-vm-oc/intrinsic.hpp>
   #include <sysio/chain/webassembly/sys-vm-oc/intrinsic_mapping.hpp>

   #include <IR/Types.h>
#endif

#include <boost/test/unit_test.hpp>

#include <string>
#include <vector>

using namespace sysio::chain;

#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
namespace {

/// Module name of the host functions injected into contracts.
const std::string injected_module = SYSIO_INJECTED_MODULE_NAME;
/// Module name of the host functions contracts import.
const std::string env_module = "env";

/// The sys-vm-oc value type of a sys-vm value type; `any`, which no host function uses, for any other value.
IR::ValueType to_ir_value_type(sysio::vm::value_type type) {
   switch (type) {
      case sysio::vm::types::i32: return IR::ValueType::i32;
      case sysio::vm::types::i64: return IR::ValueType::i64;
      case sysio::vm::types::f32: return IR::ValueType::f32;
      case sysio::vm::types::f64: return IR::ValueType::f64;
      default: return IR::ValueType::any;
   }
}

/// The sys-vm-oc function type with the parameters and result of a sys-vm host function.
const IR::FunctionType* to_ir_function_type(const sysio::vm::host_function& host_function) {
   std::vector<IR::ValueType> parameters;
   for (const sysio::vm::value_type parameter : host_function.params)
      parameters.push_back(to_ir_value_type(parameter));
   const IR::ResultType result =
      host_function.ret.empty() ? IR::ResultType::none : IR::asResultType(to_ir_value_type(host_function.ret.front()));
   return IR::FunctionType::get(result, parameters);
}

} // namespace
#endif

BOOST_AUTO_TEST_SUITE(sysvmoc_intrinsic_tests)

/// Every host function registered for sys-vm, env and injected, is the sys-vm-oc intrinsic at its own index of the
/// intrinsic table, with the identical WASM function type.
BOOST_AUTO_TEST_CASE(host_functions_match_sys_vm) {
#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
   const auto& mappings = sys_vm_host_functions_t::mappings::get();
   const sysvmoc::intrinsic_map_t& intrinsics = sysvmoc::get_intrinsic_map();
   constexpr auto intrinsic_table = sysvmoc::get_intrinsic_table();

   size_t env_functions = 0;
   size_t injected_functions = 0;
   for (const auto& [module_and_function, index] : mappings.named_mapping) {
      const auto& [module_name, function_name] = module_and_function;
      const std::string name = module_name + "." + function_name;
      BOOST_TEST_CONTEXT(name) {
         env_functions += module_name == env_module;
         injected_functions += module_name == injected_module;
         const sysio::vm::host_function& host_function = mappings.host_functions.at(index);
         BOOST_CHECK_LE(host_function.ret.size(), 1u);

         const sysvmoc::intrinsic_map_t::const_iterator intrinsic = intrinsics.find(name);
         BOOST_CHECK_MESSAGE(intrinsic != intrinsics.end(), "not a sys-vm-oc intrinsic");
         if (intrinsic != intrinsics.end()) {
            const sysvmoc::intrinsic_entry& entry = intrinsic->second;
            BOOST_CHECK_MESSAGE(entry.ordinal < intrinsic_table.size() && intrinsic_table[entry.ordinal] == name,
                                "sys-vm-oc ordinal " << entry.ordinal << " is not its index in the intrinsic table");
            const IR::FunctionType* expected = to_ir_function_type(host_function);
            BOOST_CHECK_MESSAGE(entry.type == expected, "sys-vm type " << IR::asString(expected) << ", sys-vm-oc type "
                                                                       << IR::asString(entry.type));
         }
      }
   }
   BOOST_CHECK_GT(env_functions, 0u);
   BOOST_CHECK_GT(injected_functions, 0u);
   BOOST_CHECK_EQUAL(env_functions + injected_functions, mappings.named_mapping.size());
#endif
}

BOOST_AUTO_TEST_SUITE_END()
