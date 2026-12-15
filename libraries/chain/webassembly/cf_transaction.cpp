#include <sysio/chain/webassembly/interface.hpp>
#include <sysio/chain/transaction_context.hpp>
#include <sysio/chain/apply_context.hpp>

namespace sysio { namespace chain { namespace webassembly {
   uint32_t interface::read_transaction( span<char> data ) const {
      // Always pack the transaction here: its exact pack format is part of consensus, and an alternative packed format
      // could be stored in get_packed_transaction().
      const transaction& trx = context.trx_context.packed_trx.get_transaction();
      if( data.size() == 0 )
         return fc::raw::pack_size( trx );
      return copy_to_buffer( fc::raw::pack( trx ), data, reader_result::bytes_copied );
   }

   int32_t interface::get_action( uint32_t index, span<char> buffer ) const {
      const transaction& trx = context.trx_context.packed_trx.get_transaction();
      if( index >= trx.actions.size() )
         return -1;
      if( buffer.size() == 0 )
         return fc::raw::pack_size( trx.actions[index] );
      return copy_to_buffer( fc::raw::pack( trx.actions[index] ), buffer );
   }
}}} // ns sysio::chain::webassembly
