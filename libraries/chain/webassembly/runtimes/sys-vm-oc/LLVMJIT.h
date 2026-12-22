#pragma once

#include "Inline/BasicTypes.h"
#include "IR/Module.h"

#include <vector>
#include <map>

namespace sysio { namespace chain { namespace sysvmoc {

struct instantiated_code {
   std::vector<uint8_t> code;
   std::map<unsigned, uintptr_t> function_offsets;
   uintptr_t table_offset;
   uint64_t max_frame_bytes = 0; ///< largest native stack frame of the functions, with the arguments of their calls
};

namespace LLVMJIT {
   instantiated_code instantiateModule(const IR::Module& module, uint64_t stack_size_limit, size_t generated_code_size_limit);
}
}}}
