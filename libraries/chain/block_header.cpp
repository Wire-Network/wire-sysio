#include <sysio/chain/block.hpp>
#include <sysio/chain/finalizer_authority.hpp>
#include <sysio/chain/merkle.hpp>
#include <fc/io/raw.hpp>
#include <fc/bitutil.hpp>

namespace sysio { namespace chain {
   digest_type block_header::digest()const
   {
      return digest_type::hash(*this);
   }

   uint32_t block_header::num_from_id(const block_id_type& id)
   {
      return fc::endian_reverse_u32(id._hash[0]);
   }

   block_id_type block_header::calculate_id()const
   {
      // Do not include signed_block_header attributes in id, specifically exclude producer_signature.
      block_id_type result = digest(); //fc::sha256::hash(*static_cast<const block_header*>(this));
      result._hash[0] &= 0xffffffff00000000;
      // Store the block num in the low 32 bits. Use |= rather than += to make it
      // explicit that this is bit-insertion into pre-cleared bits — no carry into
      // the hash bytes is possible regardless of future mask changes.
      result._hash[0] |= fc::endian_reverse_u32(block_num());
      return result;
   }

   header_extension_multimap block_header::validate_and_extract_header_extensions()const {
      using decompose_t = block_header_extension_types::decompose_t;

      header_extension_multimap results;

      uint16_t id_type_lower_bound = 0;

      for( size_t i = 0; i < header_extensions.size(); ++i ) {
         const auto& e = header_extensions[i];
         auto id = e.first;

         SYS_ASSERT( id >= id_type_lower_bound, invalid_block_header_extension,
                     "Block header extensions are not in the correct order (ascending id types required)"
         );

         auto iter = results.emplace(std::piecewise_construct,
            std::forward_as_tuple(id),
            std::forward_as_tuple()
         );

         auto match = decompose_t::extract<block_header_extension>( id, e.second, iter->second );
         SYS_ASSERT( match, invalid_block_header_extension,
                     "Block header extension with id type {} is not supported",  id
         );

         if( match->enforce_unique ) {
            SYS_ASSERT( i == 0 || id > id_type_lower_bound, invalid_block_header_extension,
                        "Block header extension with id type {} is not allowed to repeat", id
            );
         }


         id_type_lower_bound = id;
      }

      return results;
   }

} }
