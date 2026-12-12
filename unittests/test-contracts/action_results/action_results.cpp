#include <sysio/sysio.hpp>                   /* contract, datastream, unsigned_int */
#include <sysio/privileged.hpp>              /* blockchain_parameter_id */
#include <vector>                            /* vector */

using namespace sysio;
using namespace std;

extern "C" { 
__attribute__((sysio_wasm_import))
void set_parameters_packed( const char* params, uint32_t params_size );
__attribute__((sysio_wasm_import))
void set_action_return_value(void*, size_t);
};

/// The set_parameters_packed id of max_action_return_value_size.
static constexpr uint32_t max_action_return_value_size_id =
   static_cast<uint32_t>(blockchain_parameter_id::max_action_return_value_size);

class [[sysio::contract]] action_results : public contract {
  public:
      using contract::contract;

      [[sysio::action]]
      int actionresret() {
         return 10;
      }

      // Returns 1024+2 bytes serialized (over the 1024-byte limit)
      [[sysio::action]]
      vector<char> retoverlim() {
         return vector<char>(1024, '0');
      }

      // Returns exactly 1024 bytes serialized (at the limit)
      [[sysio::action]]
      vector<char> retlim() {
         //2 is for size of type unsigned_int
         return vector<char>(1024 - 2, '0');
      }

      // Returns 1025 bytes serialized (1 over the limit)
      [[sysio::action]]
      vector<char> ret1overlim() {
         //2 is for size of type unsigned_int
         return vector<char>(1025 - 2, '0');
      }

      /**
       * required to be called as system contract for priviledged host function call
       */
      [[sysio::action]]
      void retmaxlim() {

         char buffer[12];
         datastream<char*> ds((char*)&buffer, sizeof(buffer));
         //20mb is MAX_SIZE_OF_BYTE_ARRAYS that is defined in fc.
         //we don't use fc in contracts so using hardcode here.
         ds << unsigned_int(uint32_t(1)) << unsigned_int(max_action_return_value_size_id) << uint32_t(20*1024*1024);
         set_parameters_packed(buffer, ds.tellp());

         vector<char> ret_vec(20*1024*1024, '1');
         //return ret_vec;
         set_action_return_value( ret_vec.data(), ret_vec.size() );
      }

      [[sysio::action]]
      void setliminv() {

         char buffer[12];
         datastream<char*> ds((char*)&buffer, sizeof(buffer));
         ds << unsigned_int(uint32_t(1)) << unsigned_int(max_action_return_value_size_id) << uint32_t(20*1024*1024 + 1);
         //trying to set limit too large
         set_parameters_packed(buffer, ds.tellp());
      }

  private:
};
