#include <sysio/sysio.hpp>                   /* contract, datastream, check */
#include <sysio/privileged.hpp>              /* blockchain_parameters */
#include <vector>                            /* vector */
#include <cstring>                           /* memcmp */
using namespace sysio;
using namespace std;

#define STR_I(x) #x
#define STR(x) STR_I(x)
#define ASSERT_EQ(e1,e2) check((e1) == (e2), STR(__FILE__)STR(:)STR(__LINE__)": " #e1" != "#e2)
#define ASSERT_LESS(e1,e2) check((e1) < (e2), STR(__FILE__)STR(:)STR(__LINE__)": " #e1" < "#e2)
#define ASSERT_LE(e1,e2) check((e1) <= (e2), STR(__FILE__)STR(:)STR(__LINE__)": " #e1" <= "#e2)

#define IMPORT extern "C" __attribute__((sysio_wasm_import))

IMPORT uint32_t get_parameters_packed( const char* ids, uint32_t ids_size, char* params, uint32_t params_size);
IMPORT     void set_parameters_packed( const char* params, uint32_t params_size );

unsigned_int operator "" _ui(unsigned long long v){ return unsigned_int(v); }

uint16_t operator "" _16(unsigned long long v){ return static_cast<uint16_t>(v); }
uint32_t operator "" _32(unsigned long long v){ return static_cast<uint32_t>(v); }
uint64_t operator "" _64(unsigned long long v){ return static_cast<uint64_t>(v); }

struct params_object{
   string packed;
   template<typename T>
   params_object(T v){
      (*this)(v);
   }
   params_object(const string& params) : packed(params) {}

   bool operator == (const params_object& pp) const{
      return packed == pp.packed;
   }
   params_object& operator () (unsigned_int val){
      char buffer[4];
      datastream<char*> ds((char*)&buffer, sizeof(buffer));
      ds << val;
      ASSERT_LE(ds.tellp(), sizeof(buffer));

      packed += std::string_view{buffer, ds.tellp()};
      return *this;
   }
   params_object& operator () (uint16_t val){
      char buffer[2];
      datastream<char*> ds((char*)&buffer, sizeof(buffer));
      ds << val;
      ASSERT_EQ(ds.tellp(), sizeof(buffer));

      packed += std::string_view{buffer, ds.tellp()};
      return *this;
   }
   params_object& operator () (uint32_t val){
      char buffer[4];
      datastream<char*> ds((char*)&buffer, sizeof(buffer));
      ds << val;
      ASSERT_EQ(ds.tellp(), sizeof(buffer));

      packed += std::string_view{buffer, ds.tellp()};
      return *this;
   }
   params_object& operator () (uint64_t val){
      char buffer[8];
      datastream<char*> ds((char*)&buffer, sizeof(buffer));
      ds << val;
      ASSERT_EQ(ds.tellp(), sizeof(buffer));

      packed += std::string_view{buffer, ds.tellp()};
      return *this;
   }
   params_object& operator () (vector<unsigned_int>&& val){
      char buffer[512];
      datastream<char*> ds((char*)&buffer, sizeof(buffer));
      ds << val;
      ASSERT_LESS(ds.tellp(), sizeof(buffer));

      packed += std::string_view{buffer, ds.tellp()};
      return *this;
   }

   void set() const{
      set_parameters_packed(packed.c_str(), packed.size());
   }
   params_object get() const{
      char buffer[512];
      datastream<char*> ds((char*)&buffer, sizeof(buffer));

      auto size = get_parameters_packed(packed.c_str(), packed.size(), buffer, sizeof(buffer));
      ASSERT_LESS(size, sizeof(buffer));
      return params_object{{buffer, size}};
   }
   size_t get_size() const{
      return get_parameters_packed(packed.c_str(), packed.size(), 0, 0);
   }
};

class [[sysio::contract("params_test")]] params_test : public sysio::contract {
public:
   using sysio::contract::contract;

   [[sysio::action]] void maintest(){

      //make sure no throw for zero parameters provided
      params_object(0_ui).set();
      ASSERT_EQ(params_object(0_ui).get(),
                params_object(0_ui));

      //1 for size, 1 for id, 8 for data
      ASSERT_EQ(params_object({1_ui, 0_ui}).get_size(), 10);
      //1 for size, 1 for id, 4 for data
      ASSERT_EQ(params_object({1_ui, 1_ui}).get_size(), 6);
      // id 11 = max_authority_depth (uint16): 1 for size, 1 for id, 2 for data
      ASSERT_EQ(params_object({1_ui, 11_ui}).get_size(), 4);
      // 3 ids: 8+4+2 for data + 1 for size + 3 for ids
      ASSERT_EQ(params_object({3_ui, 0_ui, 1_ui, 11_ui}).get_size(), 18);

      blockchain_parameters old_way_params;
      params_object(1_ui)(0_ui)(1024*1024*2_64).set();
      get_blockchain_parameters(old_way_params);
      ASSERT_EQ(params_object({1_ui,0_ui}).get(),
                params_object(1_ui)(0_ui)(1024*1024*2_64));
      ASSERT_EQ(old_way_params.max_block_net_usage, 1024*1024*2);

      params_object(1_ui)(1_ui)(20*100_32).set();
      get_blockchain_parameters(old_way_params);
      ASSERT_EQ(params_object({1_ui,1_ui}).get(),
                params_object(1_ui)(1_ui)(20*100_32));
      ASSERT_EQ(old_way_params.target_block_net_usage_pct, 20*100);

      // id 11 = max_authority_depth (uint16)
      params_object(1_ui)(11_ui)(8_16).set();
      get_blockchain_parameters(old_way_params);
      ASSERT_EQ(params_object({1_ui,11_ui}).get(),
                params_object(1_ui)(11_ui)(8_16));
      ASSERT_EQ(old_way_params.max_authority_depth, 8);

      params_object(3_ui)(0_ui)(1024*1024*3_64)
                         (1_ui)(30*100_32)
                         (11_ui)(10_16).set();
      get_blockchain_parameters(old_way_params);
      ASSERT_EQ(params_object({3_ui, 0_ui, 1_ui, 11_ui}).get(),
                params_object(3_ui)(0_ui)(1024*1024*3_64)
                                   (1_ui)(30*100_32)
                                   (11_ui)(10_16));
      ASSERT_EQ(old_way_params.max_block_net_usage, 1024*1024*3);
      ASSERT_EQ(old_way_params.target_block_net_usage_pct, 30*100);
      ASSERT_EQ(old_way_params.max_authority_depth, 10);

      // All 18 params (IDs 0-17)
      // 0:max_block_net_usage 1:target_block_net_usage_pct 2:max_transaction_net_usage
      // 3:net_usage_leeway
      // 4:max_block_cpu_usage 5:target_block_cpu_usage_pct
      // 6:max_transaction_cpu_usage 7:min_transaction_cpu_usage
      // 8:max_transaction_lifetime
      // 9:max_inline_action_size 10:max_inline_action_depth(u16) 11:max_authority_depth(u16)
      // 12:max_action_return_value_size 13:max_kv_key_size 14:max_kv_value_size
      // 15:max_kv_secondary_key_size 16:notify_cpu_stipend 17:max_transaction_inline_bytes
      params_object(18_ui) (0_ui)(1024*1024*4_64)
                           (1_ui)(35*100_32)
                           (2_ui)(1024*1024*2_32)
                           (3_ui)(700_32)
                           (4_ui)(250'000_32)
                           (5_ui)(15*100_32)
                           (6_ui)(230'000_32)
                           (7_ui)(1000_32)
                           (8_ui)(30*60_32)
                           (9_ui)(1024*1024_32)
                           (10_ui)(6_16)
                           (11_ui)(9_16)
                           (12_ui)(1024_32)
                           (13_ui)(256_32)
                           (14_ui)(262144_32)
                           (15_ui)(256_32)
                           (16_ui)(150_32)
                           (17_ui)(1024*1024*3_32).set();
      get_blockchain_parameters(old_way_params);
      ASSERT_EQ(params_object({18_ui,0_ui,1_ui,2_ui,3_ui,4_ui,
                                     5_ui,6_ui,7_ui,8_ui,
                                     9_ui,10_ui,11_ui,12_ui,
                                     13_ui,14_ui,15_ui,16_ui,17_ui}).get(),
                params_object(18_ui)(0_ui)(1024*1024*4_64)
                                    (1_ui)(35*100_32)
                                    (2_ui)(1024*1024*2_32)
                                    (3_ui)(700_32)
                                    (4_ui)(250'000_32)
                                    (5_ui)(15*100_32)
                                    (6_ui)(230'000_32)
                                    (7_ui)(1000_32)
                                    (8_ui)(30*60_32)
                                    (9_ui)(1024*1024_32)
                                    (10_ui)(6_16)
                                    (11_ui)(9_16)
                                    (12_ui)(1024_32)
                                    (13_ui)(256_32)
                                    (14_ui)(262144_32)
                                    (15_ui)(256_32)
                                    (16_ui)(150_32)
                                    (17_ui)(1024*1024*3_32));
      ASSERT_EQ(old_way_params.max_block_net_usage, 1024*1024*4);
      ASSERT_EQ(old_way_params.target_block_net_usage_pct, 35*100);
      ASSERT_EQ(old_way_params.max_transaction_net_usage, 1024*1024*2);
      ASSERT_EQ(old_way_params.net_usage_leeway, 700);
      ASSERT_EQ(old_way_params.max_block_cpu_usage, 250'000);
      ASSERT_EQ(old_way_params.target_block_cpu_usage_pct, 15*100);
      ASSERT_EQ(old_way_params.max_transaction_cpu_usage, 230'000);
      ASSERT_EQ(old_way_params.min_transaction_cpu_usage, 1000);
      ASSERT_EQ(old_way_params.max_transaction_lifetime, 30*60);
      ASSERT_EQ(old_way_params.max_inline_action_size, 1024*1024);
      ASSERT_EQ(old_way_params.max_inline_action_depth, 6);
      ASSERT_EQ(old_way_params.max_authority_depth, 9);
      ASSERT_EQ(old_way_params.max_action_return_value_size, 1024);
      ASSERT_EQ(old_way_params.max_kv_key_size, 256);
      ASSERT_EQ(old_way_params.max_kv_value_size, 262144);
      ASSERT_EQ(old_way_params.max_kv_secondary_key_size, 256);
      ASSERT_EQ(old_way_params.notify_cpu_stipend, 150);
      ASSERT_EQ(old_way_params.max_transaction_inline_bytes, 1024*1024*3);

      //max_kv_key_size
      ASSERT_EQ(params_object(1_ui)(13_ui).get(),
                params_object(1_ui)(13_ui)(256_32));

      params_object(1_ui)(13_ui)(512_32).set();
      ASSERT_EQ(params_object(1_ui)(13_ui).get(),
                params_object(1_ui)(13_ui)(512_32));

      //max_kv_secondary_key_size
      params_object(1_ui)(15_ui)(512_32).set();
      ASSERT_EQ(params_object(1_ui)(15_ui).get(),
                params_object(1_ui)(15_ui)(512_32));

      //notify_cpu_stipend: 0 turns it off, and it may reach max_transaction_cpu_usage
      params_object(1_ui)(16_ui)(0_32).set();
      ASSERT_EQ(params_object(1_ui)(16_ui).get(),
                params_object(1_ui)(16_ui)(0_32));
      params_object(1_ui)(16_ui)(230'000_32).set();
      ASSERT_EQ(params_object(1_ui)(16_ui).get(),
                params_object(1_ui)(16_ui)(230'000_32));

      //max_transaction_inline_bytes may go down to config::min_max_transaction_inline_bytes
      params_object(1_ui)(17_ui)(10*1024_32).set();
      ASSERT_EQ(params_object(1_ui)(17_ui).get(),
                params_object(1_ui)(17_ui)(10*1024_32));
      params_object(1_ui)(17_ui)(2*1024*1024_32).set();
   }

   [[sysio::action]] void setthrow1(){
      //unknown configuration index
      params_object(1_ui)(100_ui).set();    
   }

   [[sysio::action]] void setthrow2(){
      //length=2, only 1 argument provided
      params_object(2_ui)(1_ui).set();    
   }

   [[sysio::action]] void setthrow3(){
      //passing argument that will fail validation
      params_object(1_ui)(1_ui)(200*100_32).set();
   }

   [[sysio::action]] void setthrow4(){
      //max_kv_key_size one past config::max_kv_key_size_limit
      params_object(1_ui)(13_ui)(513_32).set();
   }

   [[sysio::action]] void setthrow5(){
      //max_kv_secondary_key_size one past config::max_kv_key_size_limit
      params_object(1_ui)(15_ui)(513_32).set();
   }

   [[sysio::action]] void throwstipend(){
      //notify_cpu_stipend one past max_transaction_cpu_usage
      blockchain_parameters params;
      get_blockchain_parameters(params);
      params_object(1_ui)(16_ui)(uint32_t(params.max_transaction_cpu_usage + 1)).set();
   }

   [[sysio::action]] void throwinline(){
      //max_transaction_inline_bytes one below config::min_max_transaction_inline_bytes
      params_object(1_ui)(17_ui)(10*1024-1_32).set();
   }

   [[sysio::action]] void getthrow1(){
      //unknown configuration index
      params_object(1_ui)(100_ui).get();    
   }

   [[sysio::action]] void getthrow2(){
      //length=2, only 1 argument provided
      params_object(2_ui)(1_ui).get();    
   }

   [[sysio::action]] void getshort(){
      //a short buffer receives the prefix, and the full size is still returned
      auto pp = params_object(2_ui)(0_ui)(1_ui);
      const uint32_t full_size = get_parameters_packed(pp.packed.c_str(), pp.packed.size(), nullptr, 0);
      std::vector<char> full(full_size);
      ASSERT_EQ(get_parameters_packed(pp.packed.c_str(), pp.packed.size(), full.data(), full.size()), full_size);
      char buffer[4];
      ASSERT_EQ(get_parameters_packed(pp.packed.c_str(), pp.packed.size(), buffer, sizeof(buffer)), full_size);
      check(std::memcmp(buffer, full.data(), sizeof(buffer)) == 0, "short buffer must receive the prefix");
   }

   [[sysio::action]] void throwrvia1(){
      //throws when setting parameter that is not allowed because of protocol feature for
      //this parameter is not active
      
      //max_kv_key_size
      params_object(1_ui)(13_ui)(384_32).set();
      ASSERT_EQ(params_object(1_ui)(13_ui).get(),
                params_object(1_ui)(13_ui)(384_32));
   }

   [[sysio::action]] void throwrvia2(){
      //this test tries to get parameter with corresponding inactive protocol feature
      
      //max_kv_key_size
      ASSERT_EQ(params_object(1_ui)(13_ui).get(),
                params_object(1_ui)(13_ui)(384_32));
   }
};