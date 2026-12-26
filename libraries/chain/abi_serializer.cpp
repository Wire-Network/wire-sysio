#include <sysio/chain/abi_serializer.hpp>
#include <fc/slug_name.hpp>
#include <sysio/chain/asset.hpp>
#include <sysio/chain/exceptions.hpp>
#include <fc/io/raw.hpp>
#include <fc/bitset.hpp>
#include <fc/io/varint.hpp>
#include <fc/time.hpp>
#include <google/protobuf/descriptor.h>
#include <google/protobuf/descriptor.pb.h>
#include <google/protobuf/dynamic_message.h>
#include <google/protobuf/util/json_util.h>

#include <algorithm>
#include <array>
#include <limits>
#include <numeric>
#include <optional>

namespace sysio::chain {

   namespace {
      constexpr int64_t int64_min = std::numeric_limits<int64_t>::min();
      constexpr int64_t int64_max = std::numeric_limits<int64_t>::max();

      /// A type an ABI enum may be based on, and the range of member values it holds. Member values are int64
      /// (`enum_value_def::value`), so a 64- or 128-bit type holds every int64 of its signedness.
      struct enum_underlying_type {
         std::string_view name;
         int64_t          min;
         int64_t          max;
      };

      constexpr std::array enum_underlying_types{
         enum_underlying_type{"int8",    std::numeric_limits<int8_t>::min(),  std::numeric_limits<int8_t>::max()},
         enum_underlying_type{"int16",   std::numeric_limits<int16_t>::min(), std::numeric_limits<int16_t>::max()},
         enum_underlying_type{"int32",   std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max()},
         enum_underlying_type{"int64",   int64_min,                           int64_max},
         enum_underlying_type{"int128",  int64_min,                           int64_max},
         enum_underlying_type{"uint8",   0,                                   std::numeric_limits<uint8_t>::max()},
         enum_underlying_type{"uint16",  0,                                   std::numeric_limits<uint16_t>::max()},
         enum_underlying_type{"uint32",  0,                                   std::numeric_limits<uint32_t>::max()},
         enum_underlying_type{"uint64",  0,                                   int64_max},
         enum_underlying_type{"uint128", 0,                                   int64_max},
      };

      /// An unpacked enum value as a member value, or nullopt when it is not an integer within int64 and so is no
      /// member's. as_int64() alone would throw for the 128-bit variants and for a uint64 above int64_max.
      std::optional<int64_t> enum_member_value(const fc::variant& v) {
         if( v.is_int64() )
            return v.as_int64();
         if( v.is_int128() ) {
            const fc::int128 value = v.as_int128();
            if( value < int64_min || value > int64_max )
               return std::nullopt;
            return static_cast<int64_t>(value);
         }
         if( v.is_uint64() || v.is_uint128() ) {
            const fc::uint128 value = v.as_uint128();
            if( value > static_cast<fc::uint128>(int64_max) )
               return std::nullopt;
            return static_cast<int64_t>(value);
         }
         return std::nullopt;
      }

      /// Whether `file` defines types under `google.protobuf`, which is reserved for protobuf's own types: through its
      /// package, or through messages that complete the name.
      bool defines_reserved_protobuf_types(const google::protobuf::FileDescriptorProto& file) {
         using google::protobuf::DescriptorProto;
         const auto is_protobuf = [](const DescriptorProto& m) { return m.name() == "protobuf"; };
         const std::string& package = file.package();
         if( package.empty() ) {
            return std::ranges::any_of(file.message_type(), [&](const DescriptorProto& m) {
               return m.name() == "google" && std::ranges::any_of(m.nested_type(), is_protobuf);
            });
         }
         if( package == "google" )
            return std::ranges::any_of(file.message_type(), is_protobuf);
         return package == "google.protobuf" || package.starts_with("google.protobuf.");
      }

      /// Copies the files of an ABI's `protobuf_types` with only the parts that packing and decoding use: imports,
      /// messages, fields, oneofs, enums, and the options `map_entry` and `packed`. The rest, such as other options,
      /// services, extensions and reserved ranges, is left out. Refuses files that are not proto3, or that exceed the
      /// limits `abi_serializer` sets on messages, fields and names.
      class protobuf_file_copier {
      public:
         google::protobuf::FileDescriptorProto copy(const google::protobuf::FileDescriptorProto& from) {
            SYS_ASSERT( from.syntax() == "proto3", invalid_type_inside_abi,
                        "Protobuf file '{}' is not proto3", impl::limit_size(from.name()) );
            google::protobuf::FileDescriptorProto to;
            add_name(0, from.name());
            to.set_name(from.name());
            if( from.has_package() )
               to.set_package(from.package());
            to.set_syntax(from.syntax());
            *to.mutable_dependency()        = from.dependency();
            *to.mutable_public_dependency() = from.public_dependency();
            copy_messages(from.package().size(), from.message_type(), *to.mutable_message_type());
            copy_enums(from.package().size(), from.enum_type(), *to.mutable_enum_type());
            return to;
         }

      private:
         using messages_type = google::protobuf::RepeatedPtrField<google::protobuf::DescriptorProto>;
         using enums_type    = google::protobuf::RepeatedPtrField<google::protobuf::EnumDescriptorProto>;

         /// Counts the full name of `name`, defined in a scope whose own full name has `scope_size` bytes.
         /// @return the size of that full name
         size_t add_name(size_t scope_size, const std::string& name) {
            const size_t size = scope_size == 0 ? name.size() : scope_size + 1 + name.size();
            names_size += size;
            SYS_ASSERT( names_size <= abi_serializer::max_protobuf_names_size, invalid_type_inside_abi,
                        "Protobuf types define more than {} bytes of names",
                        abi_serializer::max_protobuf_names_size );
            return size;
         }

         /// Recurses into nested messages, whose depth protobuf's JSON parser has bounded.
         void copy_messages(size_t scope_size, const messages_type& from, messages_type& to) {
            for( const google::protobuf::DescriptorProto& m : from ) {
               SYS_ASSERT( ++messages <= abi_serializer::max_protobuf_messages, invalid_type_inside_abi,
                           "Protobuf types define more than {} messages", abi_serializer::max_protobuf_messages );
               SYS_ASSERT( m.field_size() <= abi_serializer::max_protobuf_message_fields, invalid_type_inside_abi,
                           "Protobuf message '{}' has more than {} fields", impl::limit_size(m.name()),
                           abi_serializer::max_protobuf_message_fields );
               const size_t message_size = add_name(scope_size, m.name());
               google::protobuf::DescriptorProto& message = *to.Add();
               message.set_name(m.name());
               if( m.options().map_entry() )
                  message.mutable_options()->set_map_entry(true);
               for( const google::protobuf::FieldDescriptorProto& f : m.field() ) {
                  add_name(message_size, f.name());
                  copy_field(f, *message.add_field());
               }
               for( const google::protobuf::OneofDescriptorProto& o : m.oneof_decl() ) {
                  add_name(message_size, o.name());
                  message.add_oneof_decl()->set_name(o.name());
               }
               copy_messages(message_size, m.nested_type(), *message.mutable_nested_type());
               copy_enums(message_size, m.enum_type(), *message.mutable_enum_type());
            }
         }

         static void copy_field(const google::protobuf::FieldDescriptorProto& from,
                                google::protobuf::FieldDescriptorProto& to) {
            SYS_ASSERT( from.type() != google::protobuf::FieldDescriptorProto::TYPE_GROUP, invalid_type_inside_abi,
                        "Protobuf field '{}' is a group, which proto3 does not have", impl::limit_size(from.name()) );
            to.set_name(from.name());
            to.set_number(from.number());
            to.set_label(from.label());
            if( from.has_type() )
               to.set_type(from.type());
            if( from.has_type_name() ) {
               SYS_ASSERT( from.type_name().starts_with('.'), invalid_type_inside_abi,
                           "Type '{}' of protobuf field '{}' does not start with a dot",
                           impl::limit_size(from.type_name()), impl::limit_size(from.name()) );
               to.set_type_name(from.type_name());
            }
            if( from.has_oneof_index() )
               to.set_oneof_index(from.oneof_index());
            if( from.has_json_name() )
               to.set_json_name(from.json_name());
            if( from.proto3_optional() )
               to.set_proto3_optional(true);
            if( from.options().has_packed() )
               to.mutable_options()->set_packed(from.options().packed());
         }

         /// The values of an enum are defined in the scope that holds the enum. Several may have the same number,
         /// whether the enum allows aliases or not.
         void copy_enums(size_t scope_size, const enums_type& from, enums_type& to) {
            for( const google::protobuf::EnumDescriptorProto& e : from ) {
               add_name(scope_size, e.name());
               google::protobuf::EnumDescriptorProto& definition = *to.Add();
               definition.set_name(e.name());
               definition.mutable_options()->set_allow_alias(true);
               for( const google::protobuf::EnumValueDescriptorProto& v : e.value() ) {
                  add_name(scope_size, v.name());
                  google::protobuf::EnumValueDescriptorProto& value = *definition.add_value();
                  value.set_name(v.name());
                  value.set_number(v.number());
               }
            }
         }

         size_t messages   = 0; ///< messages counted so far, over all files
         size_t names_size = 0; ///< bytes of the full names counted so far, over all files
      };

      /// Keeps the first error protobuf reports for a file. It reports none for a file that imports itself.
      class first_error_collector : public google::protobuf::DescriptorPool::ErrorCollector {
      public:
         void RecordError(absl::string_view, absl::string_view element, const google::protobuf::Message*, ErrorLocation,
                          absl::string_view message) override {
            if( error.empty() )
               error = impl::limit_size(element) + ": " + impl::limit_size(message);
         }

         std::string error;
      };

      /// Whether a type nested in `message`, at any depth, is a map entry that no field of the message around it uses.
      /// Protobuf checks the form of a map entry only along with the map field that uses it.
      bool has_unused_map_entry(const google::protobuf::Descriptor& message) {
         flat_set<const google::protobuf::Descriptor*> used;
         for( int i = 0; i < message.field_count(); ++i ) {
            if( message.field(i)->is_map() )
               used.insert(message.field(i)->message_type());
         }
         for( int i = 0; i < message.nested_type_count(); ++i ) {
            const google::protobuf::Descriptor* nested = message.nested_type(i);
            if( (nested->options().map_entry() && !used.contains(nested)) || has_unused_map_entry(*nested) )
               return true;
         }
         return false;
      }

      /// Whether `file` defines a map entry that no map field uses.
      bool has_unused_map_entry(const google::protobuf::FileDescriptor& file) {
         for( int i = 0; i < file.message_type_count(); ++i ) {
            if( file.message_type(i)->options().map_entry() || has_unused_map_entry(*file.message_type(i)) )
               return true;
         }
         return false;
      }
   } // namespace

   const enum_value_def* abi_serializer::find_enum_member_by_value( const enum_def& definition, int64_t value ) {
      for( const auto& member : definition.values )
         if( member.value == value )
            return &member;
      return nullptr;
   }

   const enum_value_def* abi_serializer::find_enum_member_by_name( const enum_def& definition, std::string_view name ) {
      for( const auto& member : definition.values )
         if( member.name == name )
            return &member;
      constexpr char separator = '_';
      const enum_value_def* match = nullptr;
      for( const auto& member : definition.values ) {
         const auto position = member.name.rfind( separator );
         if( position == std::string::npos || std::string_view( member.name ).substr( position + 1 ) != name )
            continue;
         if( match )
            return nullptr; // ambiguous: two members end the same way
         match = &member;
      }
      return match;
   }

   const size_t abi_serializer::max_recursion_depth;

   using std::string;
   using std::string_view;

   template <typename T>
   inline fc::variant variant_from_stream(fc::datastream<const char*>& stream) {
      T temp;
      fc::raw::unpack( stream, temp );
      return fc::variant(temp);
   }

   template <typename T>
   inline fc::variant variant_from_stream(fc::datastream<const char*>& stream, const abi_serializer::yield_function_t& yield) {
      T temp;
      fc::raw::unpack( stream, temp );
      yield(0);
      // create yield function matching fc::variant requirements, 0 for recursive depth
      return fc::variant( temp, [yield](){ yield(0); } );
   }

   /// Decodes a built-in `T[]`, calling `yield` every built_in_array_elements_per_yield elements.
   template <typename T>
   fc::variant array_from_stream(fc::datastream<const char*>& stream, const abi_serializer::yield_function_t& yield) {
      fc::unsigned_int size;
      fc::raw::unpack( stream, size );
      FC_ASSERT( size.value <= MAX_NUM_ARRAY_ELEMENTS );
      fc::variants vars;
      vars.reserve( std::min<size_t>( size.value, stream.remaining() ) ); // every built-in element takes a byte or more
      for( uint32_t i = 0; i < size.value; ++i ) {
         if( i % abi_serializer::built_in_array_elements_per_yield == 0 )
            yield(0);
         T temp;
         fc::raw::unpack( stream, temp );
         vars.emplace_back( temp );
      }
      return fc::variant( std::move(vars) );
   }

   /// Packs a built-in `T[]`, calling `yield` every built_in_array_elements_per_yield elements.
   template <typename T>
   void pack_array(const fc::variant& var, abi_serializer::pack_stream& ds,
                   const abi_serializer::yield_function_t& yield) {
      const fc::variants& vars = var.get_array();
      if( vars.size() > MAX_NUM_ARRAY_ELEMENTS )
         throw std::range_error( "too large" ); // as from_variant of a std::vector throws
      fc::raw::pack( ds, fc::unsigned_int( static_cast<uint32_t>( vars.size() ) ) );
      for( size_t i = 0; i < vars.size(); ++i ) {
         if( i % abi_serializer::built_in_array_elements_per_yield == 0 )
            yield(0);
         fc::raw::pack( ds, vars[i].as<T>() );
      }
   }

   template <typename T>
   auto pack_function() {
      return []( const fc::variant& var, abi_serializer::pack_stream& ds, bool is_array, bool is_optional,
                 const abi_serializer::yield_function_t& yield ){
         if( is_array )
            pack_array<T>( var, ds, yield );
         else if ( is_optional )
            fc::raw::pack( ds, var.as<std::optional<T>>() );
         else
            fc::raw::pack( ds,  var.as<T>());
      };
   }

   template <typename T>
   auto pack_unpack() {
      return std::make_pair<abi_serializer::unpack_function, abi_serializer::pack_function>(
         []( fc::datastream<const char*>& stream, bool is_array, bool is_optional, const abi_serializer::yield_function_t& yield) {
            if( is_array )
               return array_from_stream<T>(stream, yield);
            else if ( is_optional )
               return variant_from_stream<std::optional<T>>(stream);
            return variant_from_stream<T>(stream);
         },
         pack_function<T>()
      );
   }

   template <typename T>
   auto pack_unpack_deadline() {
      return std::make_pair<abi_serializer::unpack_function, abi_serializer::pack_function>(
         []( fc::datastream<const char*>& stream, bool is_array, bool is_optional, const abi_serializer::yield_function_t& yield) {
            if( is_array )
               return array_from_stream<T>(stream, yield);
            else if ( is_optional )
               return variant_from_stream<std::optional<T>>(stream);
            return variant_from_stream<T>(stream, yield);
         },
         pack_function<T>()
      );
   }

   abi_serializer::abi_serializer( abi_def abi, const yield_function_t& yield ) {
      configure_built_in_types();
      set_abi(std::move(abi), yield);
   }

   abi_serializer::abi_serializer( const abi_def& abi, const fc::microseconds& max_serialization_time) {
      configure_built_in_types();
      set_abi(abi, create_yield_function(max_serialization_time));
   }

   void abi_serializer::add_specialized_unpack_pack( const string& name,
                                                     std::pair<abi_serializer::unpack_function, abi_serializer::pack_function> unpack_pack ) {
      built_in_types[name] = std::move( unpack_pack );
   }

   void abi_serializer::configure_built_in_types() {

      built_in_types.emplace("bool",                      pack_unpack<uint8_t>());
      built_in_types.emplace("int8",                      pack_unpack<int8_t>());
      built_in_types.emplace("uint8",                     pack_unpack<uint8_t>());
      built_in_types.emplace("int16",                     pack_unpack<int16_t>());
      built_in_types.emplace("uint16",                    pack_unpack<uint16_t>());
      built_in_types.emplace("int32",                     pack_unpack<int32_t>());
      built_in_types.emplace("uint32",                    pack_unpack<uint32_t>());
      built_in_types.emplace("int64",                     pack_unpack<int64_t>());
      built_in_types.emplace("uint64",                    pack_unpack<uint64_t>());
      built_in_types.emplace("int128",                    pack_unpack<int128_t>());
      built_in_types.emplace("uint128",                   pack_unpack<uint128_t>());
      built_in_types.emplace("varint32",                  pack_unpack<fc::signed_int>());
      built_in_types.emplace("varuint32",                 pack_unpack<fc::unsigned_int>());

      // CDT typedefs `vint64_t` / `vuint64_t` (zpp::bits varint wrappers) to abi
      // names `varint_int64` / `varint_uint64`. The CDT DataStream operators in
      // contracts/sysio.opp.common/include/sysio.opp.common/opp_table_types.hpp
      // serialize them as plain int64/uint64 — the wire format matches the bare
      // integer type, so the abi-side decode is identical.
      built_in_types.emplace("varint_int64",              pack_unpack<int64_t>());
      built_in_types.emplace("varint_uint64",             pack_unpack<uint64_t>());

      // TODO: Add proper support for floating point types. For now this is good enough.
      built_in_types.emplace("float32",                   pack_unpack<float>());
      built_in_types.emplace("float64",                   pack_unpack<double>());
      built_in_types.emplace("float128",                  pack_unpack<softfloat128_t>());

      built_in_types.emplace("time_point",                pack_unpack<fc::time_point>());
      built_in_types.emplace("time_point_sec",            pack_unpack<fc::time_point_sec>());
      built_in_types.emplace("block_timestamp_type",      pack_unpack<block_timestamp_type>());

      built_in_types.emplace("name",                      pack_unpack<name>());

      built_in_types.emplace("bytes",                     pack_unpack<bytes>());
      built_in_types.emplace("string",                    pack_unpack<string>());

      built_in_types.emplace("checksum160",               pack_unpack<checksum160_type>());
      built_in_types.emplace("checksum256",               pack_unpack<checksum256_type>());
      built_in_types.emplace("checksum512",               pack_unpack<checksum512_type>());

      built_in_types.emplace("public_key",                pack_unpack_deadline<public_key_type>());
      built_in_types.emplace("signature",                 pack_unpack_deadline<signature_type>());

      built_in_types.emplace("symbol",                    pack_unpack<symbol>());
      built_in_types.emplace("symbol_code",               pack_unpack<symbol_code>());
      built_in_types.emplace("slug_name",                 pack_unpack<fc::slug_name>());
      built_in_types.emplace("asset",                     pack_unpack<asset>());
      built_in_types.emplace("extended_asset",            pack_unpack<extended_asset>());
      built_in_types.emplace("bitset",                    pack_unpack<fc::bitset>());
   }

   void abi_serializer::set_abi(abi_def abi, const yield_function_t& yield) {
      impl::abi_traverse_context ctx(yield, fc::microseconds{});

      SYS_ASSERT(abi.version.starts_with("sysio::abi/1."), unsupported_abi_version_exception, "ABI has an unsupported version");

      size_t types_size = abi.types.size();
      size_t structs_size = abi.structs.size();
      size_t actions_size = abi.actions.size();
      size_t tables_size = abi.tables.size();
      size_t error_messages_size = abi.error_messages.size();
      size_t variants_size = abi.variants.value.size();
      size_t action_results_size = abi.action_results.value.size();
      size_t enums_size = abi.enums.value.size();

      typedefs.clear();
      structs.clear();
      struct_fields_by_name.clear();
      actions.clear();
      tables.clear();
      error_messages.clear();
      variants.clear();
      enums.clear();
      action_results.clear();

      for( auto& st : abi.structs )
         structs[st.name] = std::move(st);

      for( auto& td : abi.types ) {
         SYS_ASSERT(!_is_type(td.new_type_name, ctx), duplicate_abi_type_def_exception,
                    "type already exists '{}'", impl::limit_size(td.new_type_name));
         typedefs[std::move(td.new_type_name)] = std::move(td.type);
      }

      for( auto& a : abi.actions )
         actions[std::move(a.name)] = std::move(a.type);

      for( auto& t : abi.tables )
         tables[std::move(t.name)] = std::move(t.type);

      for( auto& e : abi.error_messages )
         error_messages[std::move(e.error_code)] = std::move(e.error_msg);

      for( auto& v : abi.variants.value )
         variants[v.name] = std::move(v);

      for( auto& r : abi.action_results.value )
         action_results[std::move(r.name)] = std::move(r.result_type);

      for( auto& e : abi.enums.value )
         enums[e.name] = std::move(e);

      /**
       *  The ABI vector may contain duplicates which would make it
       *  an invalid ABI
       */
      SYS_ASSERT( typedefs.size() == types_size, duplicate_abi_type_def_exception, "duplicate type definition detected" );
      SYS_ASSERT( structs.size() == structs_size, duplicate_abi_struct_def_exception, "duplicate struct definition detected" );
      SYS_ASSERT( actions.size() == actions_size, duplicate_abi_action_def_exception, "duplicate action definition detected" );
      SYS_ASSERT( tables.size() == tables_size, duplicate_abi_table_def_exception, "duplicate table definition detected" );
      SYS_ASSERT( error_messages.size() == error_messages_size, duplicate_abi_err_msg_def_exception, "duplicate error message definition detected" );
      SYS_ASSERT( variants.size() == variants_size, duplicate_abi_variant_def_exception, "duplicate variant definition detected" );
      SYS_ASSERT( action_results.size() == action_results_size, duplicate_abi_action_results_def_exception, "duplicate action results definition detected" );
      SYS_ASSERT( enums.size() == enums_size, duplicate_abi_enum_def_exception, "duplicate enum definition detected" );

      // Initialize protobuf descriptors if protobuf_types is present
      pb_pool.reset();
      pb_factory.reset();
      if( !abi.protobuf_types.value.empty() ) {
         // Parsing and building the descriptors runs under the same deadline as validate(), checked between steps.
         namespace gpb = google::protobuf;
         gpb::FileDescriptorSet fds;
         gpb::util::JsonParseOptions opts;
         opts.ignore_unknown_fields = true;
         ctx.check_deadline();
         auto status = gpb::util::JsonStringToMessage(abi.protobuf_types.value, &fds, opts);
         ctx.check_deadline();
         SYS_ASSERT( status.ok(), invalid_type_inside_abi,
                     "Failed to parse protobuf_types: {}", std::string(status.message()) );
         pb_pool = std::make_shared<gpb::DescriptorPool>();
         protobuf_file_copier copier;
         for( int i = 0; i < fds.file_size(); ++i ) {
            ctx.check_deadline();
            // BuildFile itself looks up names under google.protobuf, so this check comes first.
            SYS_ASSERT( !defines_reserved_protobuf_types(fds.file(i)), invalid_type_inside_abi,
                        "Protobuf file '{}' defines types under google.protobuf, which is reserved",
                        impl::limit_size(fds.file(i).name()) );
            first_error_collector errors;
            const gpb::FileDescriptor* fd = pb_pool->BuildFileCollectingErrors(copier.copy(fds.file(i)), &errors);
            SYS_ASSERT( fd != nullptr, invalid_type_inside_abi, "Failed to build protobuf file descriptor '{}': {}",
                        impl::limit_size(fds.file(i).name()),
                        errors.error.empty() ? "no details" : errors.error );
            SYS_ASSERT( !has_unused_map_entry(*fd), invalid_type_inside_abi,
                        "Protobuf file '{}' has a map entry that no map field uses",
                        impl::limit_size(fds.file(i).name()) );
         }
         pb_factory = std::make_shared<gpb::DynamicMessageFactory>(pb_pool.get());
      }

      validate(ctx);
      index_struct_fields(ctx);
   }

   void abi_serializer::index_struct_fields( impl::abi_traverse_context& ctx ) {
      for( const auto& [name, st] : structs ) {
         ctx.check_deadline();
         vector<uint32_t> order( st.fields.size() );
         std::iota( order.begin(), order.end(), uint32_t{0} );
         std::ranges::stable_sort( order, {}, [&fields = st.fields]( uint32_t i ) -> std::string_view {
            return fields[i].name;
         } );
         struct_fields_by_name.emplace( name, std::move(order) );
      }
   }

   std::vector<const fc::variant*> abi_serializer::struct_field_values( const struct_def& st,
                                                                        const fc::variant_object& vo,
                                                                        const impl::abi_traverse_context& ctx )const {
      const auto order_itr = struct_fields_by_name.find( st.name );
      SYS_ASSERT( order_itr != struct_fields_by_name.end(), abi_exception,
                  "invariant failure: struct '{}' has no field index", impl::limit_size(st.name) );
      const vector<uint32_t>& order = order_itr->second;
      const auto field_name_of = [&fields = st.fields]( uint32_t i ) -> std::string_view { return fields[i].name; };

      std::vector<const fc::variant*> values( st.fields.size(), nullptr );
      size_t entries_read = 0;
      for( const auto& entry : vo ) {
         if( ++entries_read % struct_keys_per_deadline_check == 0 )
            ctx.check_deadline();
         const std::string_view key = entry.key();
         auto itr = std::ranges::lower_bound( order, key, {}, field_name_of );
         // The fields a key names all take its first occurrence, so a key seen before has nothing left to set.
         if( itr == order.end() || field_name_of( *itr ) != key || values[*itr] != nullptr )
            continue;
         for( ; itr != order.end() && field_name_of( *itr ) == key; ++itr )
            values[*itr] = &entry.value();
      }
      return values;
   }

   void abi_serializer::set_abi(const abi_def& abi, const fc::microseconds& max_serialization_time) {
      return set_abi(abi, create_yield_function(max_serialization_time));
   }

   bool abi_serializer::is_protobuf_type(const std::string_view& type) const {
      return type.starts_with("protobuf::") && pb_pool;
   }

   const google::protobuf::Descriptor* abi_serializer::get_pb_descriptor(const std::string_view& type) const {
      if( !pb_pool || !type.starts_with("protobuf::") ) return nullptr;
      // type is "protobuf::package.MessageType" — extract "package.MessageType"
      auto msg_name = type.substr(10); // skip "protobuf::"
      return pb_pool->FindMessageTypeByName(std::string(msg_name));
   }

   // Helper: convert a protobuf message to fc::variant (JSON object)
   static fc::variant pb_message_to_variant(const google::protobuf::Message& msg) {
      namespace gpb = google::protobuf;
      std::string json;
      gpb::util::JsonPrintOptions opts;
      opts.preserve_proto_field_names = true;
      auto status = gpb::util::MessageToJsonString(msg, &json, opts);
      SYS_ASSERT( status.ok(), unpack_exception, "Failed to convert protobuf message to JSON: {}", std::string(status.message()) );
      return fc::json::from_string(json);
   }

   // Helper: populate a protobuf message from fc::variant (JSON object)
   static void pb_variant_to_message(const fc::variant& var, google::protobuf::Message& msg) {
      namespace gpb = google::protobuf;
      auto json = fc::json::to_string(var, fc::time_point::maximum());
      gpb::util::JsonParseOptions opts;
      opts.ignore_unknown_fields = true;
      auto status = gpb::util::JsonStringToMessage(json, &msg, opts);
      SYS_ASSERT( status.ok(), pack_exception, "Failed to convert JSON to protobuf message: {}", std::string(status.message()) );
   }

   fc::variant abi_serializer::pb_binary_to_variant(const std::string_view& type, fc::datastream<const char*>& stream) const {
      auto desc = get_pb_descriptor(type);
      SYS_ASSERT( desc, unpack_exception, "Unknown protobuf type '{}'", impl::limit_size(type) );

      // Read outer varuint32 length prefix (covers inner length prefix + protobuf bytes)
      fc::unsigned_int outer_len;
      fc::raw::unpack(stream, outer_len);
      SYS_ASSERT( stream.remaining() >= outer_len.value, unpack_exception,
                  "Not enough data for protobuf message '{}': need {} bytes, have {}",
                  impl::limit_size(type), outer_len.value, stream.remaining() );

      // Read inner varuint32 length prefix (zpp_bits size_varint format)
      fc::datastream<const char*> inner_stream(stream.pos(), outer_len.value);
      fc::unsigned_int pb_len;
      fc::raw::unpack(inner_stream, pb_len);

      SYS_ASSERT( pb_len.value <= inner_stream.remaining(), unpack_exception,
                  "Protobuf message '{}': inner length {} exceeds available data {}",
                  impl::limit_size(type), pb_len.value, inner_stream.remaining() );
      SYS_ASSERT( pb_len.value == inner_stream.remaining(), unpack_exception,
                  "Protobuf message '{}': trailing data detected (inner length {} but {} bytes remain)",
                  impl::limit_size(type), pb_len.value, inner_stream.remaining() );

      auto prototype = pb_factory->GetPrototype(desc);
      std::unique_ptr<google::protobuf::Message> msg(prototype->New());
      SYS_ASSERT( msg->ParseFromArray(inner_stream.pos(), pb_len.value), unpack_exception,
                  "Failed to parse protobuf message '{}'", impl::limit_size(type) );
      stream.skip(outer_len.value);

      return pb_message_to_variant(*msg);
   }

   void abi_serializer::pb_variant_to_binary(const std::string_view& type, const fc::variant& var,
                                             pack_stream& ds) const {
      auto desc = get_pb_descriptor(type);
      SYS_ASSERT( desc, pack_exception, "Unknown protobuf type '{}'", impl::limit_size(type) );

      auto prototype = pb_factory->GetPrototype(desc);
      std::unique_ptr<google::protobuf::Message> msg(prototype->New());
      pb_variant_to_message(var, *msg);

      std::string serialized;
      SYS_ASSERT( msg->SerializeToString(&serialized), pack_exception,
                  "Failed to serialize protobuf message '{}'", impl::limit_size(type) );

      // Match CDT's zpp_bits size_varint format: outer_len + inner_varint_len + pb_bytes
      // The inner varint length prefix is what zpp_bits::out with size_varint{} produces
      fc::unsigned_int inner_len(serialized.size());
      size_t inner_len_size = fc::raw::pack_size(inner_len);
      fc::raw::pack(ds, fc::unsigned_int(inner_len_size + serialized.size()));
      fc::raw::pack(ds, inner_len);
      ds.write(serialized.data(), serialized.size());
   }

   bool abi_serializer::is_builtin_type(const std::string_view& type)const {
      return built_in_types.find(type) != built_in_types.end();
   }

   bool abi_serializer::is_struct(const std::string_view& type)const {
      return structs.find(resolve_type(type)) != structs.end();
   }

   bool abi_serializer::is_enum(const std::string_view& type)const {
      return enums.find(resolve_type(type)) != enums.end();
   }

   bool abi_serializer::is_array(const string_view& type)const {
      return type.ends_with("[]");
   }

   std::optional<fc::unsigned_int> abi_serializer::is_szarray(const string_view& type) const {
      auto pos1 = type.find_last_of('[');
      auto pos2 = type.find_last_of(']');
      if(pos1 == string_view::npos || pos2 != type.size() - 1)
         return {};
      auto pos = pos1 + 1;
      if(pos == pos2)
         return {};

      uint64_t sz = 0;
      while(pos < pos2) {
         if( ! (type[pos] >= '0' && type[pos] <= '9') )
            return {};
         sz = 10 * sz +  (type[pos] - '0');
         SYS_ASSERT( sz <= std::numeric_limits<fc::unsigned_int::base_uint>::max(), invalid_type_inside_abi,
                     "Size of fixed-size array type '{}' does not fit 32 bits", impl::limit_size(type) );
         ++pos;
      }
      return  std::optional<fc::unsigned_int>{sz};
   }

   bool abi_serializer::is_optional(const string_view& type)const {
      return type.ends_with("?");
   }

   bool abi_serializer::is_type(const std::string_view& type, const yield_function_t& yield)const {
      impl::abi_traverse_context ctx(yield, fc::microseconds{});
      return _is_type(type, ctx);
   }

   bool abi_serializer::is_type(const std::string_view& type, const fc::microseconds& max_serialization_time) const {
      return is_type(type, create_yield_function(max_serialization_time));
   }

   std::string_view abi_serializer::fundamental_type(const std::string_view& type)const {
      if( is_array(type) ) {
         return type.substr(0, type.size()-2);
      } else if (is_szarray (type) ){
         return type.substr(0, type.find_last_of('['));
      } else if ( is_optional(type) ) {
         return type.substr(0, type.size()-1);
      } else {
       return type;
      }
   }

   std::string_view abi_serializer::_remove_bin_extension(const std::string_view& type) {
      if( type.ends_with("$") )
         return type.substr(0, type.size()-1);
      else
         return type;
   }

   bool abi_serializer::_is_type(const std::string_view& rtype, impl::abi_traverse_context& ctx )const {
      auto h = ctx.enter_scope();
      auto type = fundamental_type(rtype);
      if( built_in_types.find(type) != built_in_types.end() ) return true;
      if( typedefs.find(type) != typedefs.end() ) return _is_type(typedefs.find(type)->second, ctx);
      if( structs.find(type) != structs.end() ) return true;
      if( variants.find(type) != variants.end() ) return true;
      if( enums.find(type) != enums.end() ) return true;
      if( is_protobuf_type(type) && get_pb_descriptor(type) ) return true;
      return false;
   }

   const struct_def& abi_serializer::get_struct(const std::string_view& type)const {
      auto itr = structs.find(resolve_type(type) );
      SYS_ASSERT( itr != structs.end(), invalid_type_inside_abi, "Unknown struct {}", impl::limit_size(type) );
      return itr->second;
   }

   void abi_serializer::validate( impl::abi_traverse_context& ctx )const {
      for( const auto& t : typedefs ) { try {
         vector<std::string_view> types_seen{t.first, t.second};
         auto itr = typedefs.find(t.second);
         while( itr != typedefs.end() ) {
            ctx.check_deadline();
            SYS_ASSERT( find(types_seen.begin(), types_seen.end(), itr->second) == types_seen.end(), abi_circular_def_exception,
                        "Circular reference in type {}", impl::limit_size(t.first) );
            types_seen.emplace_back(itr->second);
            itr = typedefs.find(itr->second);
         }
      } FC_CAPTURE_AND_RETHROW( "t: {}", t ) }
      for( const auto& t : typedefs ) { try {
         SYS_ASSERT(_is_type(t.second, ctx), invalid_type_inside_abi, "{}", impl::limit_size(t.second) );
      } FC_CAPTURE_AND_RETHROW( "t: {}", t ) }
      for( const auto& s : structs ) { try {
         if( s.second.base != type_name() ) {
            const struct_def* current = &s.second;
            vector<std::string_view> types_seen{current->name};
            while( current->base != type_name() ) {
               ctx.check_deadline();
               const struct_def& base = get_struct(current->base); //<-- force struct to inherit from another struct
               SYS_ASSERT( find(types_seen.begin(), types_seen.end(), base.name) == types_seen.end(), abi_circular_def_exception,
                           "Circular reference in struct {}", impl::limit_size(s.second.name) );
               types_seen.emplace_back(base.name);
               current = &base;
            }
         }
         for( const auto& field : s.second.fields ) { try {
            ctx.check_deadline();
            SYS_ASSERT(_is_type(_remove_bin_extension(field.type), ctx), invalid_type_inside_abi,
                       "{}", impl::limit_size(field.type) );
         } FC_CAPTURE_AND_RETHROW( "field: {}", field ) }
      } FC_CAPTURE_AND_RETHROW( "s: {}", s ) }
      for( const auto& s : variants ) { try {
         for( const auto& type : s.second.types ) { try {
            ctx.check_deadline();
            SYS_ASSERT(_is_type(type, ctx), invalid_type_inside_abi, "{}", impl::limit_size(type) );
         } FC_CAPTURE_AND_RETHROW( "type: {}", type ) }
      } FC_CAPTURE_AND_RETHROW( "s: {}", s ) }
      for( const auto& a : actions ) { try {
        ctx.check_deadline();
        SYS_ASSERT(_is_type(a.second, ctx), invalid_type_inside_abi, "{}", impl::limit_size(a.second) );
      } FC_CAPTURE_AND_RETHROW( "a: {}", a  ) }

      for( const auto& t : tables ) { try {
        ctx.check_deadline();
        SYS_ASSERT(_is_type(t.second, ctx), invalid_type_inside_abi, "{}", impl::limit_size(t.second) );
      } FC_CAPTURE_AND_RETHROW( "t: {}", t  ) }

      for( const auto& r : action_results ) { try {
        ctx.check_deadline();
        SYS_ASSERT(_is_type(r.second, ctx), invalid_type_inside_abi, "{}", impl::limit_size(r.second) );
      } FC_CAPTURE_AND_RETHROW( "r: {}", r  ) }
      for( const auto& en : enums ) { try {
        ctx.check_deadline();
        const auto underlying = std::ranges::find(enum_underlying_types, std::string_view{en.second.type},
                                                  &enum_underlying_type::name);
        SYS_ASSERT(underlying != enum_underlying_types.end(), invalid_type_inside_abi,
                   "enum '{}' has invalid underlying type '{}' (must be a fixed-width integer type)",
                   impl::limit_size(en.first), impl::limit_size(en.second.type) );

        flat_set<string> seen_names;
        flat_set<int64_t> seen_values;
        for( const auto& ev : en.second.values ) {
           SYS_ASSERT(seen_names.insert(ev.name).second, invalid_type_inside_abi,
                      "enum '{}' has duplicate member name '{}'", impl::limit_size(en.first), impl::limit_size(ev.name) );
           SYS_ASSERT(seen_values.insert(ev.value).second, invalid_type_inside_abi,
                      "enum '{}' has duplicate value {} (member '{}')", impl::limit_size(en.first), ev.value, impl::limit_size(ev.name) );
           SYS_ASSERT(ev.value >= underlying->min && ev.value <= underlying->max, invalid_type_inside_abi,
                      "enum '{}' value '{}' ({}) out of range for '{}'", impl::limit_size(en.first),
                      impl::limit_size(ev.name), ev.value, impl::limit_size(en.second.type) );
        }
      } FC_CAPTURE_AND_RETHROW( "enum: {}", en.first  ) }
   }

   std::string_view abi_serializer::resolve_type(const std::string_view& type)const {
      auto itr = typedefs.find(type);
      if( itr != typedefs.end() ) {
         for( auto i = typedefs.size(); i > 0; --i ) { // avoid infinite recursion
            const std::string_view& t = itr->second;
            itr = typedefs.find( t );
            if( itr == typedefs.end() ) return t;
         }
      }
      return type;
   }

   void abi_serializer::_binary_to_variant( const std::string_view& type, fc::datastream<const char *>& stream,
                                            fc::mutable_variant_object& obj, impl::binary_to_variant_context& ctx )const
   {
      auto h = ctx.enter_scope();
      auto s_itr = structs.find(type);
      SYS_ASSERT( s_itr != structs.end(), invalid_type_inside_abi, "Unknown type {}", ctx.maybe_shorten(type) );
      ctx.hint_struct_type_if_in_array( s_itr );
      const auto& st = s_itr->second;
      if( st.base != type_name() ) {
         _binary_to_variant(resolve_type(st.base), stream, obj, ctx);
      }
      bool encountered_extension = false;
      for( uint32_t i = 0; i < st.fields.size(); ++i ) {
         const auto& field = st.fields[i];
         bool extension = field.type.ends_with("$");
         encountered_extension |= extension;
         if( !stream.remaining() ) {
            if( extension ) {
               continue;
            }
            if( encountered_extension ) {
               SYS_THROW( abi_exception, "Encountered field '{}' without binary extension designation while processing struct '{}'",
                          ctx.maybe_shorten(field.name), ctx.get_path_string() );
            }
            SYS_THROW( unpack_exception, "Stream unexpectedly ended; unable to unpack field '{}' of struct '{}'",
                       ctx.maybe_shorten(field.name), ctx.get_path_string() );

         }
         auto h1 = ctx.push_to_path( impl::field_path_item{ .parent_struct_itr = s_itr, .field_ordinal = i } );
         auto field_type = resolve_type( extension ? _remove_bin_extension(field.type) : field.type );
         auto v = _binary_to_variant(field_type, stream, ctx);
         if( ctx.is_logging() && v.is_string() && field_type == "bytes" ) {
            fc::mutable_variant_object sub_obj;
            auto size = v.get_string().size() / 2; // half because it is in hex
            sub_obj( "size", size );
            if( size > impl::hex_log_max_size ) {
               sub_obj( "trimmed_hex", v.get_string().substr( 0, impl::hex_log_max_size*2 ) );
            } else {
               sub_obj( "hex", std::move( v ) );
            }
            obj( field.name, std::move(sub_obj) );
         } else {
            obj( field.name, std::move(v) );
         }
      }
   }

   fc::variant abi_serializer::_binary_to_variant( const std::string_view& type, fc::datastream<const char *>& stream,
                                                   impl::binary_to_variant_context& ctx )const
   {
      auto h = ctx.enter_scope();
      auto rtype = resolve_type(type);
      auto ftype = fundamental_type(rtype);
      auto fixed_array_sz = is_szarray(rtype);

      auto read_array = [&](fc::unsigned_int::base_uint sz) {
         SYS_ASSERT( sz <= stream.remaining() + ctx.zero_size_elements_left, unpack_exception,
                     "Array '{}' declares {} elements but only {} bytes remain", ctx.get_path_string(), sz,
                     stream.remaining() );
         ctx.hint_array_type_if_in_array();
         fc::variants vars;
         vars.reserve(std::min(sz, 1024u)); // limit the maximum size that can be reserved before data is read
         auto h1 = ctx.push_to_path( impl::array_index_path_item{} );
         for( fc::unsigned_int::base_uint i = 0; i < sz; ++i ) {
            ctx.set_array_index_of_path_back(i);
            const size_t remaining = stream.remaining();
            auto v = _binary_to_variant(ftype, stream, ctx);
            if( stream.remaining() == remaining ) {
               SYS_ASSERT( ctx.zero_size_elements_left > 0, unpack_exception,
                           "Array '{}' holds more than {} elements that decode from no bytes", ctx.get_path_string(),
                           max_zero_size_array_elements );
               --ctx.zero_size_elements_left;
            }
            // The exception below is commented out to allow array of optional as input data
            //SYS_ASSERT( !v.is_null(), unpack_exception, "Invalid packed array '${p}'", ("p", ctx.get_path_string()) );
            vars.emplace_back(std::move(v));
         }
         return fc::variant(std::move(vars));
      };

      if (fixed_array_sz) {
         return read_array(*fixed_array_sz);
      } else if( auto btype = built_in_types.find(ftype ); btype != built_in_types.end() ) {
         try {
            return btype->second.first(stream, is_array(rtype), is_optional(rtype), ctx.get_yield_function());
         } SYS_RETHROW_EXCEPTIONS( unpack_exception, "Unable to unpack {} type '{}' while processing '{}'",
                                   is_array(rtype) ? "array of built-in" : is_optional(rtype) ? "optional of built-in" : "built-in",
                                   impl::limit_size(ftype), ctx.get_path_string() )
      } else if( is_protobuf_type(ftype) ) {
         try {
            return pb_binary_to_variant(ftype, stream);
         } SYS_RETHROW_EXCEPTIONS( unpack_exception, "Unable to unpack protobuf type '{}' while processing '{}'",
                                   impl::limit_size(ftype), ctx.get_path_string() )
      }
      if ( is_array(rtype) ) {
         fc::unsigned_int size;
         try {
            fc::raw::unpack(stream, size);
         } SYS_RETHROW_EXCEPTIONS( unpack_exception, "Unable to unpack size of array '{}'", ctx.get_path_string() )
         return read_array(size.value);
      } else if ( is_optional(rtype) ) {
         char flag;
         try {
            fc::raw::unpack(stream, flag);
         } SYS_RETHROW_EXCEPTIONS( unpack_exception, "Unable to unpack presence flag of optional '{}'", ctx.get_path_string() )
         return flag ? _binary_to_variant(ftype, stream, ctx) : fc::variant();
      } else if( auto e_itr = enums.find(rtype); e_itr != enums.end() ) {
         // Enum type: read as underlying integer, return member name string.
         // Falls back to integer for values not in the enum definition.
         auto btype = built_in_types.find(e_itr->second.type);
         SYS_ASSERT( btype != built_in_types.end(), invalid_type_inside_abi,
                     "Enum '{}' has unknown underlying type '{}'", impl::limit_size(rtype), impl::limit_size(e_itr->second.type) );
         auto int_var = btype->second.first(stream, false, false, ctx.get_yield_function());
         if( const auto member_value = enum_member_value(int_var) ) {
            if( const auto* member = find_enum_member_by_value( e_itr->second, *member_value ) )
               return fc::variant(member->name);
         }
         return int_var; // Unknown value — return as integer
      } else {
         auto v_itr = variants.find(rtype);
         if( v_itr != variants.end() ) {
            ctx.hint_variant_type_if_in_array( v_itr );
            fc::unsigned_int select;
            try {
               fc::raw::unpack(stream, select);
            } SYS_RETHROW_EXCEPTIONS( unpack_exception, "Unable to unpack tag of variant '{}'", ctx.get_path_string() )
            SYS_ASSERT( (size_t)select < v_itr->second.types.size(), unpack_exception,
                        "Unpacked invalid tag ({}) for variant '{}'", select.value, ctx.get_path_string() );
            auto h1 = ctx.push_to_path( impl::variant_path_item{ .variant_itr = v_itr, .variant_ordinal = static_cast<uint32_t>(select) } );
            return fc::variants{v_itr->second.types[select], _binary_to_variant(v_itr->second.types[select], stream, ctx)};
         }
      }

      fc::mutable_variant_object mvo;
      _binary_to_variant(rtype, stream, mvo, ctx);
      // QUESTION: Is this assert actually desired? It disallows unpacking empty structs from datastream.
      SYS_ASSERT( mvo.size() > 0, unpack_exception, "Unable to unpack '{}' from stream", ctx.get_path_string() );
      return fc::variant( std::move(mvo) );
   }

   fc::variant abi_serializer::_binary_to_variant( const std::string_view& type, const bytes& binary, impl::binary_to_variant_context& ctx )const
   {
      auto h = ctx.enter_scope();
      fc::datastream<const char*> ds( binary.data(), binary.size() );
      fc::variant result = _binary_to_variant(type, ds, ctx);
      ctx.check_deadline(); // a result finished past the deadline is not accepted
      return result;
   }

   fc::variant abi_serializer::binary_to_variant( const std::string_view& type, const bytes& binary, const yield_function_t& yield, bool short_path )const {
      impl::binary_to_variant_context ctx(*this, yield, fc::microseconds{}, type);
      ctx.short_path = short_path;
      return _binary_to_variant(type, binary, ctx);
   }

   fc::variant abi_serializer::binary_to_variant( const std::string_view& type, const bytes& binary, const fc::microseconds& max_action_data_serialization_time, bool short_path )const {
      impl::binary_to_variant_context ctx(*this, create_depth_yield_function(), max_action_data_serialization_time, type);
      ctx.short_path = short_path;
      return _binary_to_variant(type, binary, ctx);
   }

   fc::variant abi_serializer::binary_to_variant( const std::string_view& type, fc::datastream<const char*>& binary, const yield_function_t& yield, bool short_path )const {
      impl::binary_to_variant_context ctx(*this, yield, fc::microseconds{}, type);
      ctx.short_path = short_path;
      fc::variant result = _binary_to_variant(type, binary, ctx);
      ctx.check_deadline(); // a result finished past the deadline is not accepted
      return result;
   }

   fc::variant abi_serializer::binary_to_variant( const std::string_view& type, fc::datastream<const char*>& binary, const fc::microseconds& max_action_data_serialization_time, bool short_path )const {
      impl::binary_to_variant_context ctx(*this, create_depth_yield_function(), max_action_data_serialization_time, type);
      ctx.short_path = short_path;
      fc::variant result = _binary_to_variant(type, binary, ctx);
      ctx.check_deadline(); // a result finished past the deadline is not accepted
      return result;
   }

   void abi_serializer::_variant_to_binary( const std::string_view& type, const fc::variant& var, pack_stream& ds,
                                            impl::variant_to_binary_context& ctx )const
   { try {
      auto h = ctx.enter_scope();
      auto rtype = resolve_type(type);

      auto v_itr = variants.end();
      auto s_itr = structs.end();
      auto fixed_array_sz = is_szarray(rtype);

      auto pack_array = [&](const vector<fc::variant>& vars) {
         auto h1 = ctx.push_to_path(impl::array_index_path_item{});
         auto h2 = ctx.disallow_extensions_unless(false);

         int64_t i = 0;
         for (const auto& var : vars) {
            ctx.set_array_index_of_path_back(i);
            _variant_to_binary(fundamental_type(rtype), var, ds, ctx);
            ++i;
         }
      };
      if (fixed_array_sz) {
         size_t sz = *fixed_array_sz;
         ctx.hint_array_type_if_in_array();
         const vector<fc::variant>& vars = var.get_array();
         SYS_ASSERT( vars.size() == sz, pack_exception,
                     "Incorrect number of values provided ({}) for fixed-size ({}) array type", vars.size(), sz);
         pack_array(vars);
      } else if( auto btype = built_in_types.find(fundamental_type(rtype)); btype != built_in_types.end() ) {
         btype->second.second(var, ds, is_array(rtype), is_optional(rtype), ctx.get_yield_function());
      } else if( is_protobuf_type(fundamental_type(rtype)) ) {
         try {
            pb_variant_to_binary(fundamental_type(rtype), var, ds);
         } SYS_RETHROW_EXCEPTIONS( pack_exception, "Unable to pack protobuf type '{}' while processing '{}'",
                                   impl::limit_size(fundamental_type(rtype)), ctx.get_path_string() )
      } else if ( is_array(rtype) ) {
         ctx.hint_array_type_if_in_array();
         const vector<fc::variant>& vars = var.get_array();
         fc::raw::pack(ds, (fc::unsigned_int)vars.size());
         pack_array(vars);
      } else if( is_optional(rtype) ) {
         char flag = !var.is_null();
         fc::raw::pack(ds, flag);
         if( flag ) {
            _variant_to_binary(fundamental_type(rtype), var, ds, ctx);
         }
      } else if( auto e_itr = enums.find(rtype); e_itr != enums.end() ) {
         // Enum type: accept a member name (exact, else a unique prefix-stripped match through
         // find_enum_member_by_name) or an integer value.
         auto btype = built_in_types.find(e_itr->second.type);
         SYS_ASSERT( btype != built_in_types.end(), invalid_type_inside_abi,
                     "Enum '{}' has unknown underlying type '{}'", ctx.maybe_shorten(rtype), ctx.maybe_shorten(e_itr->second.type) );
         fc::variant val_to_pack;
         if( var.is_string() ) {
            const auto& name_str = var.get_string();
            const auto* member = find_enum_member_by_name( e_itr->second, name_str );
            SYS_ASSERT( member, pack_exception,
                        "Unknown or ambiguous enum value '{}' for enum '{}' while processing '{}'",
                        ctx.maybe_shorten(name_str), ctx.maybe_shorten(rtype), ctx.get_path_string() );
            val_to_pack = fc::variant(member->value);
         } else {
            val_to_pack = var;
         }
         btype->second.second(val_to_pack, ds, false, false, ctx.get_yield_function());
      } else if( (v_itr = variants.find(rtype)) != variants.end() ) {
         ctx.hint_variant_type_if_in_array( v_itr );
         auto& v = v_itr->second;
         SYS_ASSERT( var.is_array() && var.size() == 2, pack_exception,
                    "Expected input to be an array of two items while processing variant '{}'", ctx.get_path_string() );
         SYS_ASSERT( var[size_t(0)].is_string(), pack_exception,
                    "Encountered non-string as first item of input array while processing variant '{}'", ctx.get_path_string() );
         auto variant_type_str = var[size_t(0)].get_string();
         auto it = find(v.types.begin(), v.types.end(), variant_type_str);
         SYS_ASSERT( it != v.types.end(), pack_exception,
                     "Specified type '{}' in input array is not valid within the variant '{}'",
                     ctx.maybe_shorten(variant_type_str), ctx.get_path_string() );
         fc::raw::pack(ds, fc::unsigned_int(it - v.types.begin()));
         auto h1 = ctx.push_to_path( impl::variant_path_item{ .variant_itr = v_itr, .variant_ordinal = static_cast<uint32_t>(it - v.types.begin()) } );
         _variant_to_binary( *it, var[size_t(1)], ds, ctx );
      } else if( (s_itr = structs.find(rtype)) != structs.end() ) {
         ctx.hint_struct_type_if_in_array( s_itr );
         const auto& st = s_itr->second;

         if( var.is_object() ) {
            const auto& vo = var.get_object();

            if( st.base != type_name() ) {
               auto h2 = ctx.disallow_extensions_unless(false);
               _variant_to_binary(resolve_type(st.base), var, ds, ctx);
            }
            const std::vector<const fc::variant*> values = struct_field_values( st, vo, ctx );
            const fc::variant absent;
            bool disallow_additional_fields = false;
            for( uint32_t i = 0; i < st.fields.size(); ++i ) {
               const auto& field = st.fields[i];
               bool present = values[i] != nullptr;
               if( present || is_optional(field.type) ) {
                  if( disallow_additional_fields )
                     SYS_THROW( pack_exception, "Unexpected field '{}' found in input object while processing struct '{}'",
                                ctx.maybe_shorten(field.name), ctx.get_path_string() );
                  {
                     auto h1 = ctx.push_to_path( impl::field_path_item{ .parent_struct_itr = s_itr, .field_ordinal = i } );
                     auto h2 = ctx.disallow_extensions_unless( &field == &st.fields.back() );
                     _variant_to_binary(_remove_bin_extension(field.type), present ? *values[i] : absent, ds, ctx);
                  }
               } else if( field.type.ends_with("$") && ctx.extensions_allowed() ) {
                  disallow_additional_fields = true;
               } else if( disallow_additional_fields ) {
                  SYS_THROW( abi_exception, "Encountered field '{}' without binary extension designation while processing struct '{}'",
                             ctx.maybe_shorten(field.name), ctx.get_path_string() );
               } else {
                  SYS_THROW( pack_exception, "Missing field '{}' in input object while processing struct '{}'",
                             ctx.maybe_shorten(field.name), ctx.get_path_string() );
               }
            }
         } else if( var.is_array() ) {
            const auto& va = var.get_array();
            SYS_ASSERT( st.base == type_name(), invalid_type_inside_abi,
                        "Using input array to specify the fields of the derived struct '{}'; input arrays are currently only allowed for structs without a base",
                        ctx.get_path_string() );
            for( uint32_t i = 0; i < st.fields.size(); ++i ) {
               const auto& field = st.fields[i];
               if( va.size() > i ) {
                  auto h1 = ctx.push_to_path( impl::field_path_item{ .parent_struct_itr = s_itr, .field_ordinal = i } );
                  auto h2 = ctx.disallow_extensions_unless( &field == &st.fields.back() );
                  _variant_to_binary(_remove_bin_extension(field.type), va[i], ds, ctx);
               } else if( field.type.ends_with("$") && ctx.extensions_allowed() ) {
                  break;
               } else {
                  SYS_THROW( pack_exception, "Early end to input array specifying the fields of struct '{}'; require input for field '{}'",
                             ctx.get_path_string(), ctx.maybe_shorten(field.name) );
               }
            }
         } else {
            SYS_THROW( pack_exception, "Unexpected input encountered while processing struct '{}'", ctx.get_path_string() );
         }
      } else {
         SYS_THROW( invalid_type_inside_abi, "Unknown type {}", ctx.maybe_shorten(type) );
      }
   } FC_CAPTURE_AND_RETHROW("") }

   bytes abi_serializer::_variant_to_binary( const std::string_view& type, const fc::variant& var, impl::variant_to_binary_context& ctx )const
   {
      pack_stream scratch;
      return _variant_to_binary_with_scratch(type, var, scratch, ctx);
   }

   bytes abi_serializer::_variant_to_binary_with_scratch( const std::string_view& type, const fc::variant& var,
                                                          pack_stream& scratch,
                                                          impl::variant_to_binary_context& ctx )const
   { try {
      auto h = ctx.enter_scope();
      if( !_is_type(type, ctx) ) {
         return var.as<bytes>();
      }

      scratch.seekp(0);
      scratch.storage().clear();
      _variant_to_binary(type, var, scratch, ctx);
      ctx.check_deadline(); // a result finished past the deadline is not accepted
      const bytes& packed = scratch.storage();
      return bytes(packed.begin(), packed.begin() + scratch.tellp());
   } FC_CAPTURE_AND_RETHROW("") }

   bytes abi_serializer::variant_to_binary( const std::string_view& type, const fc::variant& var, const yield_function_t& yield, bool short_path )const {
      impl::variant_to_binary_context ctx(*this, yield, fc::microseconds{}, type);
      ctx.short_path = short_path;
      return _variant_to_binary(type, var, ctx);
   }

   bytes abi_serializer::variant_to_binary( const std::string_view& type, const fc::variant& var, const fc::microseconds& max_action_data_serialization_time, bool short_path ) const {
      impl::variant_to_binary_context ctx(*this, create_depth_yield_function(), max_action_data_serialization_time, type);
      ctx.short_path = short_path;
      return _variant_to_binary(type, var, ctx);
   }

   void  abi_serializer::variant_to_binary( const std::string_view& type, const fc::variant& var, fc::datastream<char*>& ds, const yield_function_t& yield, bool short_path )const {
      impl::variant_to_binary_context ctx(*this, yield, fc::microseconds{}, type);
      ctx.short_path = short_path;
      pack_stream packed;
      _variant_to_binary(type, var, packed, ctx);
      ctx.check_deadline(); // a result finished past the deadline is not accepted
      ds.write(packed.storage().data(), packed.tellp());
   }

   void  abi_serializer::variant_to_binary( const std::string_view& type, const fc::variant& var, fc::datastream<char*>& ds, const fc::microseconds& max_action_data_serialization_time, bool short_path ) const {
      impl::variant_to_binary_context ctx(*this, create_depth_yield_function(), max_action_data_serialization_time, type);
      ctx.short_path = short_path;
      pack_stream packed;
      _variant_to_binary(type, var, packed, ctx);
      ctx.check_deadline(); // a result finished past the deadline is not accepted
      ds.write(packed.storage().data(), packed.tellp());
   }

   type_name abi_serializer::get_action_type(name action)const {
      auto itr = actions.find(action);
      if( itr != actions.end() ) return itr->second;
      return type_name();
   }
   type_name abi_serializer::get_table_type(const string_view& table)const {
      auto itr = tables.find(table);
      if( itr != tables.end() ) return itr->second;
      return type_name();
   }

   type_name abi_serializer::get_action_result_type(name action_result)const {
      auto itr = action_results.find(action_result);
      if( itr != action_results.end() ) return itr->second;
      return type_name();
   }

   std::optional<string> abi_serializer::get_error_message( uint64_t error_code )const {
      auto itr = error_messages.find( error_code );
      if( itr == error_messages.end() )
         return std::optional<string>();

      return itr->second;
   }

   namespace impl {

      fc::scoped_exit<std::function<void()>> abi_traverse_context::enter_scope() {
         std::function<void()> callback = [this](){ --recursion_depth; };

         ++recursion_depth;
         yield( recursion_depth );

         return {std::move(callback)};
      }

      void abi_traverse_context::limit_to_one_action() {
         fc::time_point deadline = action_data_deadline;
         if( max_action_serialization_time.count() > 0 )
            deadline = std::min( deadline, fc::time_point::now().safe_add( max_action_serialization_time ) );
         if( deadline == fc::time_point::maximum() )
            return;
         yield = [deadline, y = yield, max = max_action_serialization_time]( size_t depth ) {
            y( depth ); // the provided yield, which may bound the whole conversion
            SYS_ASSERT( fc::time_point::now() < deadline, abi_serialization_deadline_exception,
                        "serialization action data time limit {}us exceeded", max );
         };
      }

      abi_serializer::pack_stream& abi_traverse_context::action_data_scratch() {
         if( !action_data_scratch_stream )
            action_data_scratch_stream = std::make_shared<abi_serializer::pack_stream>();
         return *action_data_scratch_stream;
      }

      void abi_traverse_context_with_path::set_path_root( const std::string_view& type ) {
         auto rtype = abis.resolve_type(type);

         if( abis.is_array(rtype) ) {
            root_of_path =  array_type_path_root{};
         } else {
            auto itr1 = abis.structs.find(rtype);
            if( itr1 != abis.structs.end() ) {
               root_of_path = struct_type_path_root{ .struct_itr = itr1 };
            } else {
               auto itr2 = abis.variants.find(rtype);
               if( itr2 != abis.variants.end() ) {
                  root_of_path = variant_type_path_root{ .variant_itr = itr2 };
               }
            }
         }
      }

      fc::scoped_exit<std::function<void()>> abi_traverse_context_with_path::push_to_path( const path_item& item ) {
         std::function<void()> callback = [this](){
            SYS_ASSERT( path.size() > 0, abi_exception,
                        "invariant failure in variant_to_binary_context: path is empty on scope exit" );
            path.pop_back();
         };

         path.push_back( item );

         return {std::move(callback)};
      }

      void abi_traverse_context_with_path::set_array_index_of_path_back( uint32_t i ) {
         SYS_ASSERT( path.size() > 0, abi_exception, "path is empty" );

         auto& b = path.back();

         SYS_ASSERT( std::holds_alternative<array_index_path_item>(b), abi_exception, "trying to set array index without first pushing new array index item" );

         std::get<array_index_path_item>(b).array_index = i;
      }

      void abi_traverse_context_with_path::hint_array_type_if_in_array() {
         if( path.size() == 0 || !std::holds_alternative<array_index_path_item>(path.back()) )
            return;

         std::get<array_index_path_item>(path.back()).type_hint = array_type_path_root{};
      }

      void abi_traverse_context_with_path::hint_struct_type_if_in_array( const map<type_name, struct_def>::const_iterator& itr ) {
         if( path.size() == 0 || !std::holds_alternative<array_index_path_item>(path.back()) )
            return;

         std::get<array_index_path_item>(path.back()).type_hint = struct_type_path_root{ .struct_itr = itr };
      }

      void abi_traverse_context_with_path::hint_variant_type_if_in_array( const map<type_name, variant_def>::const_iterator& itr ) {
         if( path.size() == 0 || !std::holds_alternative<array_index_path_item>(path.back()) )
            return;

         std::get<array_index_path_item>(path.back()).type_hint = variant_type_path_root{ .variant_itr = itr };
      }

      constexpr size_t const_strlen( const char* str )
      {
          return (*str == 0) ? 0 : const_strlen(str + 1) + 1;
      }

      void output_name( std::ostream& s, const string_view& str, bool shorten, size_t max_length = 64 ) {
         constexpr size_t min_num_characters_at_ends = 4;
         constexpr size_t preferred_num_tail_end_characters = 6;
         constexpr const char* fill_in = "...";

         static_assert( min_num_characters_at_ends <= preferred_num_tail_end_characters,
                        "preferred number of tail end characters cannot be less than the imposed absolute minimum" );

         constexpr size_t fill_in_length = const_strlen( fill_in );
         constexpr size_t min_length = fill_in_length + 2*min_num_characters_at_ends;
         constexpr size_t preferred_min_length = fill_in_length + 2*preferred_num_tail_end_characters;

         max_length = std::max( max_length, min_length );

         if( !shorten || str.size() <= max_length ) {
            s << str;
            return;
         }

         size_t actual_num_tail_end_characters = preferred_num_tail_end_characters;
         if( max_length < preferred_min_length ) {
            actual_num_tail_end_characters = min_num_characters_at_ends + (max_length - min_length)/2;
         }

         s.write( str.data(), max_length - fill_in_length - actual_num_tail_end_characters );
         s.write( fill_in, fill_in_length );
         s.write( str.data() + (str.size() - actual_num_tail_end_characters), actual_num_tail_end_characters );
      }

      struct generate_path_string_visitor {
         using result_type = void;

         generate_path_string_visitor( bool shorten_names, bool track_only )
         : shorten_names(shorten_names), track_only( track_only )
         {}

         std::stringstream s;
         bool              shorten_names = false;
         bool              track_only     = false;
         path_item         last_path_item;

         void add_dot() {
            s << ".";
         }

         void operator()( const empty_path_item& item ) {
         }

         void operator()( const array_index_path_item& item ) {
            if( track_only ) {
               last_path_item = item;
               return;
            }

            s << "[" << item.array_index << "]";
         }

         void operator()( const field_path_item& item ) {
            if( track_only ) {
               last_path_item = item;
               return;
            }

            const auto& str = item.parent_struct_itr->second.fields.at(item.field_ordinal).name;
            output_name( s, str, shorten_names );
         }

         void operator()( const variant_path_item& item ) {
            if( track_only ) {
               last_path_item = item;
               return;
            }

            s << "<variant(" << item.variant_ordinal << ")=";
            const auto& str = item.variant_itr->second.types.at(item.variant_ordinal);
            output_name( s, str, shorten_names );
            s << ">";
         }

         void operator()( const empty_path_root& item ) {
         }

         void operator()( const array_type_path_root& item ) {
            s << "ARRAY";
         }

         void operator()( const struct_type_path_root& item ) {
            const auto& str = item.struct_itr->first;
            output_name( s, str, shorten_names );
         }

         void operator()( const variant_type_path_root& item ) {
            const auto& str = item.variant_itr->first;
            output_name( s, str, shorten_names );
         }
      };

      struct path_item_type_visitor {
         using result_type = void;

         path_item_type_visitor( std::stringstream& s, bool shorten_names )
         : s(s), shorten_names(shorten_names)
         {}

         std::stringstream& s;
         bool               shorten_names = false;

         void operator()( const empty_path_item& item ) {
         }

         void operator()( const array_index_path_item& item ) {
            const auto& th = item.type_hint;
            if( std::holds_alternative<struct_type_path_root>(th) ) {
               const auto& str = std::get<struct_type_path_root>(th).struct_itr->first;
               output_name( s, str, shorten_names );
            } else if( std::holds_alternative<variant_type_path_root>(th) ) {
               const auto& str = std::get<variant_type_path_root>(th).variant_itr->first;
               output_name( s, str, shorten_names );
            } else if( std::holds_alternative<array_type_path_root>(th) ) {
               s << "ARRAY";
            } else {
               s << "UNKNOWN";
            }
         }

         void operator()( const field_path_item& item ) {
            const auto& str = item.parent_struct_itr->second.fields.at(item.field_ordinal).type;
            output_name( s, str, shorten_names );
         }

         void operator()( const variant_path_item& item ) {
            const auto& str = item.variant_itr->second.types.at(item.variant_ordinal);
            output_name( s, str, shorten_names );
         }
      };

      string abi_traverse_context_with_path::get_path_string()const {
         bool full_path = !short_path;
         bool shorten_names = short_path;

         generate_path_string_visitor visitor(shorten_names, !full_path);
         if( full_path )
            std::visit( visitor, root_of_path );
         for( size_t i = 0, n = path.size(); i < n; ++i ) {
            if( full_path && !std::holds_alternative<array_index_path_item>(path[i]) )
               visitor.add_dot();

            std::visit( visitor, path[i] );

         }

         if( !full_path ) {
            if( std::holds_alternative<empty_path_item>(visitor.last_path_item) ) {
               std::visit( visitor, root_of_path );
            } else {
               path_item_type_visitor vis2(visitor.s, shorten_names);
               std::visit(vis2, visitor.last_path_item);
            }
         }

         return visitor.s.str();
      }

      string abi_traverse_context_with_path::maybe_shorten( const std::string_view& str ) {
         if( !short_path )
            return std::string(str);

         std::stringstream s;
         output_name( s, str, true );
         return s.str();
      }

      string limit_size( const std::string_view& str ) {
         std::stringstream s;
         output_name( s, str, false );
         return s.str();
      }

      fc::scoped_exit<std::function<void()>> variant_to_binary_context::disallow_extensions_unless( bool condition ) {
         std::function<void()> callback = [old_allow_extensions=allow_extensions, this](){
            allow_extensions = old_allow_extensions;
         };

         if( !condition ) {
            allow_extensions = false;
         }

         return {std::move(callback)};
      }
   }

} // namespace sysio::chain

namespace fc {

void to_variant(const sysio::chain::abi_def& abi, fc::variant& v) {
   fc::mutable_variant_object mvo;
   fc::reflector<sysio::chain::abi_def>::visit(
      fc::to_variant_visitor<sysio::chain::abi_def>(mvo, abi)
   );
   // protobuf_types: omit when empty, otherwise replace string with JSON object
   if( abi.protobuf_types.value.empty() ) {
      mvo.erase("protobuf_types");
   } else {
      mvo["protobuf_types"] = fc::json::from_string(abi.protobuf_types.value);
   }
   v = std::move(mvo);
}

void from_variant(const fc::variant& v, sysio::chain::abi_def& abi) {
   // Strip protobuf_types before reflector visit (it's a JSON object but stored as string)
   fc::variant clean_v;
   if( v.is_object() && v.get_object().contains("protobuf_types") ) {
      fc::mutable_variant_object mvo(v.get_object());
      auto pt = mvo["protobuf_types"];
      mvo.erase("protobuf_types");
      clean_v = fc::variant(std::move(mvo));
      fc::reflector<sysio::chain::abi_def>::visit(
         fc::from_variant_visitor<sysio::chain::abi_def>(clean_v.get_object(), abi)
      );
      // Handle protobuf_types: accept JSON object or string and stringify it
      if( pt.is_object() ) {
         abi.protobuf_types.value = fc::json::to_string(pt, fc::time_point::maximum());
      } else if( pt.is_string() ) {
         abi.protobuf_types.value = pt.get_string();
      }
   } else {
      fc::reflector<sysio::chain::abi_def>::visit(
         fc::from_variant_visitor<sysio::chain::abi_def>(v.get_object(), abi)
      );
   }
}

} // namespace fc
