#include <fc/variant.hpp>
#include <fc/variant_multiprecision.hpp>
#include <fc/variant_object.hpp>
#include <fc/exception/exception.hpp>
#include <fc/crypto/base64.hpp>
#include <fc/crypto/hex.hpp>
#include <fc/detail/integer_range.hpp>
#include <boost/scoped_array.hpp>
#include <fc/reflect/variant.hpp>
#include <fc/io/json.hpp>
#include <fc/io/json_stream.hpp>
#include <fc/utf8.hpp>
#include <algorithm>
#include <cassert>
#include <cmath>
#include <concepts>
#include <cstring>
#include <format>
#include <functional>
#include <limits>
#include <string_view>
#include <type_traits>
#include <utility>
#include <fc/int256.hpp>
#include <fc/reflect/typename.hpp>
#include <fc/string.hpp>

namespace fc
{
// _data always contains live characters. Copy representations to and from live typed values; no scalar or pointer
// object needs to exist in _data, including after byte-wise copy or move.
template <typename T>
T variant::load_payload() const {
   static_assert(std::is_trivially_copyable_v<T>);
   static_assert(sizeof(T) < sizeof(_data), "payload must not overwrite the type tag");
   T value;
   std::memcpy(&value, _data.data(), sizeof(value));
   return value;
}

template <typename T>
void variant::store_payload(std::type_identity_t<T> value) {
   static_assert(std::is_trivially_copyable_v<T>);
   static_assert(sizeof(T) < sizeof(_data), "payload must not overwrite the type tag");
   std::memcpy(_data.data(), &value, sizeof(value));
}

/**
 *  The TypeID is stored in the 'last byte' of the variant.
 */
void set_variant_type( variant* v, variant::type_id t)
{
   char* data = reinterpret_cast<char*>(v);
   data[ sizeof(variant) -1 ] = t;
}

namespace {

// SSO layout:
//   bytes 0..13 : string content
//   byte  14    : string length (0..14)
//   byte  15    : type tag (variant::string_sso_type)
//
// Heap layout for the same logical string type (string_type):
//   bytes 0..7  : std::string* (pointer to heap-allocated owning string)
//   bytes 8..14 : unused
//   byte  15    : type tag (variant::string_type)
//
// String construction picks SSO when the source size is <= sso_max_length;
// every other code path branches on the tag to decide whether to read
// inline bytes or dereference the heap pointer.

constexpr std::size_t sso_length_byte_index = 14;

// Length is stored in a single signed-char byte; round-trip through write_sso /
// read_sso uses static_cast<char> on write and static_cast<unsigned char> on read.
// Bumping sso_max_length above 127 would make the on-write cast set the sign bit
// and silently corrupt the read length.
static_assert(variant::sso_max_length < 128,
              "SSO length byte is signed; sso_max_length must stay below 128");

inline void write_sso( variant* v, const char* src, std::size_t len ) {
   char* data = reinterpret_cast<char*>(v);
   if (len) std::memcpy(data, src, len);
   data[sso_length_byte_index] = static_cast<char>(len);
   set_variant_type(v, variant::string_sso_type);
}

inline std::string_view read_sso( const variant* v ) {
   const char* data = reinterpret_cast<const char*>(v);
   const auto len = static_cast<unsigned char>(data[sso_length_byte_index]);
   return std::string_view{ data, len };
}

} // anonymous namespace

inline void variant::make_string_inline_or_heap(std::string_view src) {
   if (src.size() <= variant::sso_max_length) {
      write_sso(this, src.data(), src.size());
   } else {
      store_payload<std::string*>(new std::string(src));
      set_variant_type(this, variant::string_type);
   }
}

variant::variant()
{
   set_variant_type( this, null_type );
}

variant::variant( fc::nullptr_t )
{
   set_variant_type( this, null_type );
}

variant::variant( uint8_t val )
{
   store_payload<uint64_t>(val);
   set_variant_type( this, uint64_type );
}

variant::variant( int8_t val )
{
   store_payload<int64_t>(val);
   set_variant_type( this, int64_type );
}

variant::variant( uint16_t val )
{
   store_payload<uint64_t>(val);
   set_variant_type( this, uint64_type );
}

variant::variant( int16_t val )
{
   store_payload<int64_t>(val);
   set_variant_type( this, int64_type );
}

variant::variant( uint32_t val )
{
   store_payload<uint64_t>(val);
   set_variant_type( this, uint64_type );
}

variant::variant( int32_t val )
{
   store_payload<int64_t>(val);
   set_variant_type( this, int64_type );
}

variant::variant( uint64_t val )
{
   store_payload<uint64_t>(val);
   set_variant_type( this, uint64_type );
}

variant::variant( int64_t val )
{
   store_payload<int64_t>(val);
   set_variant_type( this, int64_type );
}

variant::variant(fc::uint128 val)
{
   store_payload<std::string*>(new std::string(fc::to_string(val)));
   set_variant_type( this, uint128_type );
}

variant::variant(fc::int128 val)
{
   store_payload<std::string*>(new std::string(fc::to_string(val)));
   set_variant_type( this, int128_type );
}

variant::variant( const int256& val )
{
   store_payload<std::string*>(new std::string(val.str()));
   set_variant_type( this, int256_type );
}

variant::variant(const fc::uint256& val) {
   store_payload<std::string*>(new std::string(val.str()));
   set_variant_type( this, uint256_type );
}

variant::variant( float val )
{
   store_payload<double>(val);
   set_variant_type( this, double_type );
}

variant::variant( double val )
{
   store_payload<double>(val);
   set_variant_type( this, double_type );
}

variant::variant( bool val )
{
   store_payload<bool>(val);
   set_variant_type( this, bool_type );
}

variant::variant( char* str )
{
   make_string_inline_or_heap(std::string_view{str});
}

variant::variant( const char* str )
{
   make_string_inline_or_heap(std::string_view{str});
}

// TODO: do a proper conversion to utf8
variant::variant( wchar_t* str )
{
   size_t len = wcslen(str);
   boost::scoped_array<char> buffer(new char[len]);
   for (unsigned i = 0; i < len; ++i)
     buffer[i] = (char)str[i];
   make_string_inline_or_heap(std::string_view{buffer.get(), len});
}

// TODO: do a proper conversion to utf8
variant::variant( const wchar_t* str )
{
   size_t len = wcslen(str);
   boost::scoped_array<char> buffer(new char[len]);
   for (unsigned i = 0; i < len; ++i)
     buffer[i] = (char)str[i];
   make_string_inline_or_heap(std::string_view{buffer.get(), len});
}

variant::variant( std::string val )
{
   // Fast path: if the source string fits inline, we never touch the heap
   // even if the source itself happens to be heap-allocated.  The source's
   // own destructor runs after the move, so its memory is reclaimed too.
   if (val.size() <= sso_max_length) {
      write_sso(this, val.data(), val.size());
   } else {
      store_payload<std::string*>(new std::string(std::move(val)));
      set_variant_type( this, string_type );
   }
}
variant::variant( std::string_view val )
{
   make_string_inline_or_heap(val);
}
variant::variant( blob val )
{
   store_payload<blob*>(new blob(std::move(val)));
   set_variant_type( this, blob_type );
}

variant::variant( variant_object obj)
{
   store_payload<variant_object*>(new variant_object(std::move(obj)));
   set_variant_type(this,  object_type );
}
variant::variant( mutable_variant_object obj)
{
   store_payload<variant_object*>(new variant_object(std::move(obj)));
   set_variant_type(this,  object_type );
}

variant::variant( variants arr )
{
   store_payload<variants*>(new variants(std::move(arr)));
   set_variant_type(this,  array_type );
}


// Direct-aliasing detector for variant::operator=(const variant&).  Aliased self-assignment (rhs refers to storage
// owned by lhs) is undefined behaviour: operator= writes through lhs while still reading from rhs, which the write
// would invalidate.  Returns false when rhs aliases lhs's heap object directly:
//   v = v.get_array()[i]    (rhs is an element of lhs's vector)
//   v = v.get_object()["k"]  (rhs is a value of one of lhs's entries)
// Deeper nesting (rhs reachable through an inner array/object owned by lhs) remains UB but may slip past undetected.
// Only ever called from assert(), so it (and the operator= call site) compile out under NDEBUG.
//
// Pointer comparisons via < / >= between unrelated objects are unspecified per [expr.rel]; std::less<T*> is
// guaranteed by the standard ([comparisons]/2) to provide a strict total order across all object pointers, so
// it is safe even when &v does not lie within dst_vec's storage.
bool variant::_rhs_not_aliased( const variant* lhs, const variant& v )
{
   const auto t = lhs->get_type();
   if( t == variant::array_type ) {
      const variants& dst_vec = *lhs->load_payload<variants*>();
      const variant* begin = dst_vec.data();
      const variant* end   = begin + dst_vec.size();
      std::less<const variant*> less;
      return less(&v, begin) || !less(&v, end);
   }
   if( t == variant::object_type ) {
      const variant_object& dst_vo = *lhs->load_payload<variant_object*>();
      for( const auto& entry : dst_vo ) {
         if( &entry.value() == &v ) return false;
      }
   }
   return true;
}

void variant::clear()
{
   switch( get_type() )
   {
     case object_type:
        delete load_payload<variant_object*>();
        break;
     case array_type:
        delete load_payload<variants*>();
        break;
     case string_type:
     case int128_type:
     case uint128_type:
     case int256_type:
     case uint256_type:
        // All four use new std::string(...) storage (see ctors above).
        delete load_payload<std::string*>();
        break;
     case blob_type:
        delete load_payload<blob*>();
        break;
     case string_sso_type:
        // Inline content; no heap allocation to free.
        break;
     default:
        break;
   }
   set_variant_type( this, null_type );
}

variant::variant( const variant& v )
{
   const auto t = v.get_type();
   switch( t )
   {
       case object_type:
          store_payload<variant_object*>(new variant_object(*v.load_payload<variant_object*>()));
          set_variant_type( this, object_type );
          return;
       case array_type:
          store_payload<variants*>(new variants(*v.load_payload<variants*>()));
          set_variant_type( this,  array_type );
          return;
       case string_type:
       case int128_type:
       case uint128_type:
       case int256_type:
       case uint256_type:
          // All four use new std::string(...) storage (see ctors above);
          // deep-copy so destructors don't double-free or leak.
          store_payload<std::string*>(new std::string(*v.load_payload<std::string*>()));
          set_variant_type( this, t );
          return;
       case blob_type:
          store_payload<blob*>(new blob(*v.load_payload<blob*>()));
          set_variant_type( this, blob_type );
          return;
       case string_sso_type:
          // Inline bytes copy via the byte-array assignment below; no
          // heap allocation needed.  Falls through to the default arm.
       default:
          _data = v._data;
   }
}

variant::variant( variant&& v )
{
   _data = v._data;
   set_variant_type( &v, null_type );
}

variant::~variant()
{
   clear();
}

variant& variant::operator=( variant&& v )
{
   if( this == &v ) return *this;
   clear();
   _data = v._data;
   set_variant_type( &v, null_type );
   return *this;
}

variant& variant::operator=( const variant& v )
{
   if( this == &v )
      return *this;

   // Aliased self-assignment is undefined behaviour: rhs may not refer to storage owned by lhs.  Both the same-type
   // fast path and the different-type clear()+new path read from rhs while writing through lhs, and the write
   // invalidates rhs mid-operation.  The previous fc::variant had the same UB contract via the clear()-then-new
   // pattern; this preserves it.  Debug builds catch the common direct-aliasing cases via the assertion below.
   assert( _rhs_not_aliased( this, v )
           && "fc::variant operator=(const&): rhs aliases storage owned by lhs (UB)" );

   const auto src_type = v.get_type();

   // Same-type fast path: reuse the existing heap object instead of delete-then-new.  For string/object/array/blob
   // (and the std::string-backed multi-precision integer encodings) this skips an alloc+free pair.  Inline encodings
   // fall through to the bytes-copy default arm.
   if( get_type() == src_type ) {
      switch( src_type ) {
         case object_type:
            *load_payload<variant_object*>() = *v.load_payload<variant_object*>();
            return *this;
         case array_type:
            *load_payload<variants*>() = *v.load_payload<variants*>();
            return *this;
         case blob_type:
            *load_payload<blob*>() = *v.load_payload<blob*>();
            return *this;
         case int128_type:
         case uint128_type:
         case int256_type:
         case uint256_type:
         case string_type:
            *load_payload<std::string*>() = *v.load_payload<std::string*>();
            return *this;
         default:
            // Inline (null/int/uint/double/bool/string_sso): bytes-copy.
            _data = v._data;
            return *this;
      }
   }

   // Different type: replace the heap object.  Mirrors the variant copy ctor's per-type allocation and matches the
   // previous clear()-then-new semantics.
   clear();
   switch( src_type ) {
      case object_type:
         store_payload<variant_object*>(new variant_object(*v.load_payload<variant_object*>()));
         break;
      case array_type:
         store_payload<variants*>(new variants(*v.load_payload<variants*>()));
         break;
      case string_type:
      case int128_type:
      case uint128_type:
      case int256_type:
      case uint256_type:
         // All five share new std::string(...) storage (see ctors above).
         store_payload<std::string*>(new std::string(*v.load_payload<std::string*>()));
         break;
      case blob_type:
         store_payload<blob*>(new blob(*v.load_payload<blob*>()));
         break;
      case string_sso_type:
      default:
         // Inline (null/int/uint/double/bool/string_sso): bytes-copy.
         _data = v._data;
   }
   set_variant_type( this, src_type );
   return *this;
}

void  variant::visit( const visitor& v )const
{
   switch( get_type() )
   {
      case null_type:
         v.handle();
         return;
      case int64_type:
         v.handle(load_payload<int64_t>());
         return;
      case uint64_type:
         v.handle(load_payload<uint64_t>());
         return;
      case int128_type:
         v.handle(std::string_view{*load_payload<std::string*>()});
         return;
      case uint128_type:
         v.handle(std::string_view{*load_payload<std::string*>()});
         return;
      case int256_type:
         v.handle(std::string_view{*load_payload<std::string*>()});
         return;
      case uint256_type:
         v.handle(std::string_view{*load_payload<std::string*>()});
         return;

      case double_type:
         v.handle(load_payload<double>());
         return;
      case bool_type:
         v.handle(load_payload<bool>());
         return;
      case string_type:
         v.handle(std::string_view{*load_payload<std::string*>()});
         return;
      case string_sso_type:
         v.handle( read_sso(this) );
         return;
      case array_type:
         v.handle(*load_payload<variants*>());
         return;
      case object_type:
         v.handle(*load_payload<variant_object*>());
         return;
      case blob_type:
         v.handle(*load_payload<blob*>());
         return;
      default:
         FC_THROW_EXCEPTION( assert_exception, "Invalid Type / Corrupted Memory" );
   }
}

variant::type_id variant::get_type()const
{
   return (type_id)reinterpret_cast<const char*>(this)[sizeof(*this)-1];
}

bool variant::is_null()const
{
   return get_type() == null_type;
}

bool variant::is_string()const
{
   const auto t = get_type();
   return t == string_type || t == string_sso_type;
}
bool variant::is_bool()const
{
   return get_type() == bool_type;
}
bool variant::is_double()const
{
   return get_type() == double_type;
}
bool variant::is_uint64()const
{
   return get_type() == uint64_type;
}

bool variant::is_int128() const {
   return get_type() == int128_type;
}

bool variant::is_uint128() const {
   return get_type() == uint128_type;
}

bool variant::is_int256() const {
   return get_type() == int256_type;
}

bool variant::is_uint256() const {
   return get_type() == uint256_type;
}

bool variant::is_int64()const
{
   return get_type() == int64_type;
}

bool variant::is_integer()const
{
   switch( get_type() )
   {
      case int64_type:
      case uint64_type:
      case int128_type:
      case uint128_type:
      case int256_type:
      case uint256_type:
      case bool_type:
         return true;
      default:
         return false;
   }
   return false;
}
bool variant::is_numeric()const
{
   switch( get_type() )
   {
      case int64_type:
      case uint64_type:
      case int256_type:
      case uint256_type:
      case double_type:
      case bool_type:
         return true;
      default:
         return false;
   }
   return false;
}

bool variant::is_object()const
{
   return get_type() == object_type;
}

bool variant::is_array()const
{
   return get_type() == array_type;
}
bool variant::is_blob()const
{
   return get_type() == blob_type;
}

namespace {

/// Throws the parse_error_exception for `value`, a number outside the range of the integer type `T`.
template<std::integral T>
[[noreturn]] void throw_out_of_integer_range(const auto value) {
   detail::throw_out_of_range(std::format("{}", value), get_typename<T>::name(),
                              std::to_string(std::numeric_limits<T>::min()),
                              std::to_string(std::numeric_limits<T>::max()));
}

/// `value` as a `T`.
/// @throw parse_error_exception if `value` is outside the range of `T`
template<std::integral T>
T checked_cast(const std::integral auto value) {
   if (!std::in_range<T>(value))
      throw_out_of_integer_range<T>(value);
   return static_cast<T>(value);
}

/// `value` truncated toward zero, as a `T`.
/// @throw parse_error_exception if the truncated value is outside the range of `T`, or `value` is NaN
template<std::integral T>
T truncating_cast(const double value) {
   // Zero and powers of two are exact in a double, where the maximum of T itself may not be.
   constexpr double min          = static_cast<double>(std::numeric_limits<T>::min());
   constexpr double max_plus_one = 2.0 * static_cast<double>(T{1} << (std::numeric_limits<T>::digits - 1));
   const double     truncated    = std::trunc(value);
   if (!(truncated >= min && truncated < max_plus_one)) // NaN fails both comparisons
      throw_out_of_integer_range<T>(value);
   return static_cast<T>(truncated);
}

} // anonymous namespace

int64_t variant::as_int64()const
{
   switch( get_type() )
   {
      case string_type:
          return to_int64(*load_payload<std::string*>());
      case string_sso_type:
          return to_int64(read_sso(this));
      case double_type:
          return truncating_cast<int64_t>(load_payload<double>());
      case int64_type:
          return load_payload<int64_t>();
      case uint64_type:
          return checked_cast<int64_t>(load_payload<uint64_t>());
      case bool_type:
          return load_payload<bool>();
      case null_type:
          return 0;
      default:
         FC_THROW_EXCEPTION( bad_cast_exception, "Invalid cast from {} to int64", get_type() );
   }
}

uint64_t variant::as_uint64()const
{ try {
   switch( get_type() )
   {
      case string_type:
          return to_uint64(*load_payload<std::string*>());
      case string_sso_type:
          return to_uint64(read_sso(this));
      case double_type:
          return truncating_cast<uint64_t>(load_payload<double>());
      case int64_type:
          return checked_cast<uint64_t>(load_payload<int64_t>());
      case uint64_type:
          return load_payload<uint64_t>();
      case bool_type:
          return static_cast<uint64_t>(load_payload<bool>());
      case null_type:
          return 0;
      default:
         FC_THROW_EXCEPTION( bad_cast_exception,"Invalid cast from {} to uint64", get_type());
   }
} FC_CAPTURE_AND_RETHROW( "{}", fc::json::to_log_string(*this) ) }

fc::int128 variant::as_int128() const
{
   switch( get_type() )
   {
   case int64_type:
      return static_cast<fc::int128>(load_payload<int64_t>());
   case uint64_type:
      return static_cast<fc::int128>(load_payload<uint64_t>());
   case int128_type:
   case uint128_type:
   case string_type:
   case string_sso_type:
      return fc::int128_from_string(as_string());
   case bool_type:
      return static_cast<fc::int128>(load_payload<bool>());
   case null_type:
      return 0;
   default:
      FC_THROW_EXCEPTION( bad_cast_exception, "Invalid cast from {} to int128", get_type() );
   }
}

fc::uint128 fc::variant::as_uint128()const
{ try {
   switch( get_type() )
   {
   case int64_type:
   case int128_type: {
      const fc::int128 value = as_int128();
      if( value < 0 )
         detail::throw_out_of_range<fc::uint128>( as_string() );
      return static_cast<fc::uint128>(value);
   }
   case uint64_type:
      return static_cast<fc::uint128>(load_payload<uint64_t>());
   case uint128_type:
   case string_type:
   case string_sso_type:
      return fc::uint128_from_string(as_string());
   case bool_type:
      return static_cast<fc::uint128>(load_payload<bool>());
   case null_type:
      return 0;
   default:
      FC_THROW_EXCEPTION( bad_cast_exception,"Invalid cast from {} to uint128", get_type());
   }
} FC_CAPTURE_AND_RETHROW( "{}", fc::json::to_log_string(*this) ) }

fc::int256 fc::variant::as_int256()const
{
   switch( get_type() )
   {
   case int64_type:
      return fc::int256(load_payload<int64_t>());
   case uint64_type:
      return fc::int256(load_payload<uint64_t>());
   case int256_type:
   case uint256_type:
   case string_type:
   case string_sso_type:
      return detail::parse_256bit<fc::int256>(as_string(), detail::hex_prefix_rule::required);
   case bool_type:
      return int256(load_payload<bool>());
   case null_type:
      return 0;
   default:
      FC_THROW_EXCEPTION( bad_cast_exception, "Invalid cast from {} to int256", get_type() );
   }
}

fc::uint256 fc::variant::as_uint256()const
{ try {
   switch( get_type() )
   {
   case int64_type: {
      const int64_t value = load_payload<int64_t>();
      if( value < 0 )
         detail::throw_out_of_256bit_range<fc::uint256>( as_string() );
      return fc::uint256(value);
   }
   case uint64_type:
      return fc::uint256(load_payload<uint64_t>());
   case int256_type:
   case uint256_type:
   case string_type:
   case string_sso_type:
      return detail::parse_256bit<fc::uint256>(as_string(), detail::hex_prefix_rule::required);
   case bool_type:
      return uint256(load_payload<bool>());
   case null_type:
      return 0;
   default:
      FC_THROW_EXCEPTION( bad_cast_exception,"Invalid cast from {} to uint256", get_type());
   }
} FC_CAPTURE_AND_RETHROW( "{}", fc::json::to_log_string(*this) ) }


double  variant::as_double()const
{
   switch( get_type() )
   {
      case string_type:
          return to_double(*load_payload<std::string*>());
      case string_sso_type:
          return to_double(read_sso(this));
      case double_type:
          return load_payload<double>();
      case int64_type:
          return static_cast<double>(load_payload<int64_t>());
      case uint64_type:
          return static_cast<double>(load_payload<uint64_t>());
      case bool_type:
          return load_payload<bool>();
      case null_type:
          return 0;
      default:
         FC_THROW_EXCEPTION( bad_cast_exception, "Invalid cast from {} to double", get_type() );
   }
}

bool  variant::as_bool()const
{
   auto bool_from_string_view = [](std::string_view s) -> bool {
      if( s == "true" )  return true;
      if( s == "false" ) return false;
      FC_THROW_EXCEPTION( bad_cast_exception, "Cannot convert string to bool (only \"true\" or \"false\" can be converted)" );
   };
   switch( get_type() )
   {
      case string_type:
          return bool_from_string_view(*load_payload<std::string*>());
      case string_sso_type:
          return bool_from_string_view( read_sso(this) );
      case double_type:
          return load_payload<double>() != 0.0;
      case int64_type:
          return load_payload<int64_t>() != 0;
      case uint64_type:
          return load_payload<uint64_t>() != 0;
      case bool_type:
          return load_payload<bool>();
      case null_type:
          return false;
      default:
         FC_THROW_EXCEPTION( bad_cast_exception, "Invalid cast from {} to bool", get_type() );
   }
}

static std::string s_fc_to_string(double d)
{
   // Non-finite spellings are formatted explicitly rather than left to the C library the
   // stringstream delegates to: glibc prints "-nan" for a negative NaN while Apple's libc
   // drops the sign and prints "nan", so platform formatting would make the emitted bytes
   // differ across platforms and diverge from the streaming path (fc/reflect/json_stream.hpp),
   // which pins these exact shapes.  NaN never compares, so its sign must come from signbit.
   if( std::isnan( d ) )
      return std::signbit( d ) ? "-nan" : "nan";
   if( std::isinf( d ) )
      return std::signbit( d ) ? "-inf" : "inf";
   // +2 is required to ensure that the double is rounded correctly when read back in.  http://docs.oracle.com/cd/E19957-01/806-3568/ncg_goldberg.html
   std::stringstream ss;
   ss << std::setprecision(std::numeric_limits<double>::digits10 + 2) << std::fixed << d;
   return ss.str();
}

std::string variant::as_string()const
{
   switch( get_type() )
   {
      case uint128_type:
      case int128_type:
      case uint256_type:
      case int256_type:
      case string_type:
          return *load_payload<std::string*>();
      case string_sso_type:
          return std::string{ read_sso(this) };
      case double_type:
          return s_fc_to_string(load_payload<double>());
      case int64_type:
          return std::to_string(load_payload<int64_t>());
      case uint64_type:
          return std::to_string(load_payload<uint64_t>());
      case bool_type:
          return load_payload<bool>() ? "true" : "false";
      case blob_type:
          if( get_blob().data.size() )
             return base64_encode( get_blob().data.data(), get_blob().data.size() );
          return std::string();
      case null_type:
          return std::string();
      default:
      FC_THROW_EXCEPTION( bad_cast_exception, "Invalid cast from {} to string", get_type() );
   }
}


/// @throw if get_type() != array_type | null_type
variants&         variant::get_array()
{
  if( get_type() == array_type )
     return *load_payload<variants*>();

  FC_THROW_EXCEPTION( bad_cast_exception, "Invalid cast from {} to Array", get_type() );
}
blob&         variant::get_blob()
{
  if( get_type() == blob_type )
     return *load_payload<blob*>();

  FC_THROW_EXCEPTION( bad_cast_exception, "Invalid cast from {} to Blob", get_type() );
}
const blob&         variant::get_blob()const
{
  if( get_type() == blob_type )
     return *load_payload<blob*>();

  FC_THROW_EXCEPTION( bad_cast_exception, "Invalid cast from {} to Blob", get_type() );
}

blob variant::as_blob()const
{
   switch( get_type() )
   {
      case null_type: return blob();
      case blob_type: return get_blob();
      case string_type:
      case string_sso_type:
      {
         std::string_view str = get_string();
         if( str.size() == 0 ) return blob();
         try {
            // pre-5.0 versions of variant added `=` to end of base64 encoded string in as_string() above.
            // fc version of base64_decode allows for extra `=` at the end of the string.
            // Other base64 decoders will not accept the extra `=`.
            std::vector<char> b64 = base64_decode( str );
            return { std::move(b64) };
         } catch(const std::exception&) {
            // unable to decode, return the raw chars
         }
         return blob( { std::vector<char>( str.begin(), str.end() ) } );
      }
      case object_type:
      case array_type:
         FC_THROW_EXCEPTION( bad_cast_exception, "Invalid cast from {} to Blob", get_type() );
      default:
         return blob( { std::vector<char>( (char*)&_data, (char*)&_data + sizeof(_data) ) } );
   }
}


/// @throw if get_type() != array_type
const variants&       variant::get_array()const
{
  if( get_type() == array_type )
     return *load_payload<variants*>();
  FC_THROW_EXCEPTION( bad_cast_exception, "Invalid cast from {} to Array", get_type() );
}


/// @throw if get_type() != object_type | null_type
variant_object&        variant::get_object()
{
  if( get_type() == object_type )
     return *load_payload<variant_object*>();
  FC_THROW_EXCEPTION( bad_cast_exception, "Invalid cast from {} to Object", get_type() );
}

const variant& variant::operator[]( const char* key )const
{
    return get_object()[key];
}
const variant&    variant::operator[]( size_t pos )const
{
    return get_array()[pos];
}
        /// @pre is_array()
size_t            variant::size()const
{
    return get_array().size();
}

size_t variant::estimated_size()const
{
   switch( get_type() )
   {
   case null_type:
   case int64_type:
   case uint64_type:
   case double_type:
   case bool_type:
      return sizeof(*this);
   case int128_type:
   case uint128_type:
   case int256_type:
   case uint256_type:
   case string_type:
   case string_sso_type:
      // estimated_size is allowed to over-report; SSO content lives inside
      // *this so the +sizeof(std::string) here is a harmless over-count and
      // keeps the formula uniform across both string encodings.
      return as_string().length() + sizeof(std::string) + sizeof(*this);
   case array_type:
   {
      const auto& arr = get_array();
      auto arr_size = arr.size();
      size_t sum = sizeof(*this) + sizeof(variants);
      for (size_t iter = 0; iter < arr_size; ++iter) {
         sum += arr[iter].estimated_size();
      }
      return sum;
   }
   case object_type:
      return get_object().estimated_size() + sizeof(*this);
   case blob_type:
      return sizeof(blob) + get_blob().data.size() + sizeof(*this);
   default:
      FC_THROW_EXCEPTION( assert_exception, "Invalid Type / Corrupted Memory" );
   }
}

std::string_view          variant::get_string()const
{
  switch( get_type() ) {
     case string_type:
        return *load_payload<std::string*>();
     case string_sso_type: return read_sso(this);
     default: break;
  }
  FC_THROW_EXCEPTION( bad_cast_exception, "Invalid cast from type '{}' to string", get_type() );
}

/// @throw if get_type() != object_type
const variant_object&  variant::get_object()const
{
  if( get_type() == object_type )
     return *load_payload<variant_object*>();
  FC_THROW_EXCEPTION( bad_cast_exception, "Invalid cast from type '{}' to Object", get_type() );
}

void from_variant( const variant& var,  variants& vo )
{
   vo = var.get_array();
}

//void from_variant( const variant& var,  variant_object& vo )
//{
//   vo  = var.get_object();
//}

void from_variant( const variant& var,  variant& vo ) { vo = var; }

namespace {

/**
 * Converts `var` to `T`, an integer type narrower than the 64 bits a variant holds an integer in.
 *
 * Accepts what variant::as_int64() and variant::as_uint64() accept: an integer, a double (truncated toward zero), a
 * decimal string, a bool, and null as zero.
 *
 * @throw parse_error_exception if the value is outside the range of `T`, or a string is not a decimal integer
 * @throw bad_cast_exception if `var` holds a type that does not convert to an integer
 */
template<std::integral T>
   requires(std::numeric_limits<T>::digits < std::numeric_limits<double>::digits)
T as_narrow_integer(const variant& var) {
   switch (var.get_type()) {
   case variant::int64_type:
      return checked_cast<T>(var.as_int64());
   case variant::uint64_type:
      return checked_cast<T>(var.as_uint64());
   case variant::double_type:
      return truncating_cast<T>(var.as_double());
   case variant::string_type:
   case variant::string_sso_type: {
      // A negative number is parsed as signed, so it is a range error for an unsigned `T`, not a parse error.
      const std::string_view text = var.get_string();
      return text.starts_with('-') ? checked_cast<T>(to_int64(text)) : checked_cast<T>(to_uint64(text));
   }
   default: // a bool, or null as zero; any other type throws bad_cast_exception
      return std::is_signed_v<T> ? checked_cast<T>(var.as_int64()) : checked_cast<T>(var.as_uint64());
   }
}

} // anonymous namespace

void to_variant( const uint8_t& var,  variant& vo )  { vo = uint64_t(var); }
void from_variant( const variant& var,  uint8_t& vo ){ vo = as_narrow_integer<uint8_t>(var); }

void to_variant( const int8_t& var,  variant& vo )  { vo = int64_t(var); }
void from_variant( const variant& var,  int8_t& vo ){ vo = as_narrow_integer<int8_t>(var); }

void to_variant( const uint16_t& var,  variant& vo )  { vo = uint64_t(var); }
void from_variant( const variant& var,  uint16_t& vo ){ vo = as_narrow_integer<uint16_t>(var); }

void to_variant( const int16_t& var,  variant& vo )  { vo = int64_t(var); }
void from_variant( const variant& var,  int16_t& vo ){ vo = as_narrow_integer<int16_t>(var); }

void to_variant( const uint32_t& var,  variant& vo )  { vo = uint64_t(var); }
void from_variant( const variant& var,  uint32_t& vo )
{
   vo = as_narrow_integer<uint32_t>(var);
}

void to_variant( const int32_t& var,  variant& vo )  {
   vo = int64_t(var);
}

void from_variant( const variant& var,  int32_t& vo )
{
   vo = as_narrow_integer<int32_t>(var);
}

// to_variant/from_variant for unsigned __int128 and __int128 are now
// provided by int128.cpp via fc::uint128/fc::int128 (same underlying type)

void from_variant( const variant& var,  int64_t& vo )
{
   vo = var.as_int64();
}

void from_variant( const variant& var,  uint64_t& vo )
{
   vo = var.as_uint64();
}

void to_variant(const fc::int256& val, fc::variant& vo) {
   vo = fc::variant(val);
}

void to_variant(const fc::uint256& val, fc::variant& vo) {
   vo = fc::variant(val);
}

void from_variant(const fc::variant& var, fc::int256& vo) {
   vo = var.as_int256();
}

void from_variant(const fc::variant& var, fc::uint256& vo) {
   vo = var.as_uint256();
}

void from_variant( const variant& var,  bool& vo )
{
   vo = var.as_bool();
}

void from_variant( const variant& var,  double& vo )
{
   vo = var.as_double();
}

void from_variant( const variant& var,  float& vo )
{
   vo = static_cast<float>(var.as_double());
}

void to_variant( const std::string& s, variant& v )
{
   v = variant( std::string(s) );
}

void from_variant( const variant& var,  std::string& vo )
{
   vo = var.as_string();
}

void to_variant( const std::vector<char>& var,  variant& vo )
{
   FC_ASSERT( var.size() <= MAX_SIZE_OF_BYTE_ARRAYS );
   if( var.size() )
      vo = variant(to_hex(var.data(),var.size()));
   else vo = "";
}
void to_json_stream( const std::vector<char>& var,  json_writer& w )
{
   FC_ASSERT( var.size() <= MAX_SIZE_OF_BYTE_ARRAYS );
   // value_hex with size 0 emits `""` already; no separate empty branch needed.
   w.value_hex(var.data(), var.size());
}
void from_variant( const variant& var,  std::vector<char>& vo )
{
   std::string_view str = var.get_string();
   FC_ASSERT( str.size() <= 2*MAX_SIZE_OF_BYTE_ARRAYS ); // Doubled because hex strings needs two characters per byte
   FC_ASSERT( str.size() % 2 == 0, "the length of hex string should be even number" );
   vo.resize( str.size() / 2 );
   if( vo.size() ) {
      size_t r = from_hex( str, vo.data(), vo.size() );
      FC_ASSERT( r == vo.size() );
   }
}

void to_variant( const blob& b, variant& v ) {
   v = variant(base64_encode(b.data.data(), b.data.size()));
}

void to_json_stream( const blob& b, json_writer& w ) {
   w.value_string(base64_encode(b.data.data(), b.data.size()));
}

void from_variant( const variant& v, blob& b ) {
   b.data = base64_decode(v.as_string());
}

void to_variant( const UInt<8>& n, variant& v ) { v = uint64_t(n); }
// TODO: warn on overflow?
void from_variant( const variant& v, UInt<8>& n ) { n = static_cast<uint8_t>(v.as_uint64()); }

void to_variant( const UInt<16>& n, variant& v ) { v = uint64_t(n); }
// TODO: warn on overflow?
void from_variant( const variant& v, UInt<16>& n ) { n = static_cast<uint16_t>(v.as_uint64()); }

void to_variant( const UInt<32>& n, variant& v ) { v = uint64_t(n); }
// TODO: warn on overflow?
void from_variant( const variant& v, UInt<32>& n ) { n = static_cast<uint32_t>(v.as_uint64()); }

void to_variant( const UInt<64>& n, variant& v ) { v = uint64_t(n); }
void from_variant( const variant& v, UInt<64>& n ) { n = v.as_uint64(); }

// Assign through the boost base: number's converting operator= is selected for the derived fc::uint256 and
// fc::int256 and does not compile.
void to_variant( const UInt<256>& n, variant& v ) { v = n.str(); }
void from_variant( const variant& v, UInt<256>& n ) { n = static_cast<const UInt<256>&>(v.as_uint256()); }

void to_variant( const Int<256>& n, variant& v ) { v = n.str(); }
void from_variant( const variant& v, Int<256>& n ) { n = static_cast<const Int<256>&>(v.as_int256()); }

constexpr size_t minimize_max_size = 1024;

// same behavior as std::string::substr only removes invalid utf8, and lower ascii
void clean_append( std::string& app, const std::string_view& s, size_t pos = 0, size_t len = std::string::npos ) {
   std::string_view sub = s.substr( pos, len );
   app.reserve( app.size() + sub.size() );
   const bool escape_control_chars = false;
   app += escape_string( sub, nullptr, escape_control_chars );
}

std::string format_string( const std::string& frmt, const variant_object& args, bool minimize )
{
   std::string result;
   const std::string& format = ( minimize && frmt.size() > minimize_max_size ) ?
         frmt.substr( 0, minimize_max_size ) + "..." : frmt;

   const auto arg_num = (args.size() == 0) ? 1 : args.size();
   const auto max_format_size = std::max(minimize_max_size, format.size());
   // limit each arg size when minimize is set
   const auto minimize_sub_max_size = minimize ? ( max_format_size - format.size() ) / arg_num :  minimize_max_size;
   // reserve space for each argument replaced by ...
   result.reserve( max_format_size + 3 * args.size());
   size_t prev = 0;
   size_t next = format.find( '$' );
   while( prev != std::string::npos && prev < format.size() ) {
      if( next != std::string::npos ) {
         clean_append( result, format, prev, next - prev );
      } else {
         clean_append( result, format, prev );
      }

      // if we got to the end, return it.
      if( next == std::string::npos ) {
         return result;
      } else if( minimize && result.size() > minimize_max_size ) {
         result += "...";
         return result;
      }

      // if we are not at the end, then update the start
      prev = next + 1;

      if( format[prev] == '{' ) {
         // if the next char is a open, then find close
         next = format.find( '}', prev );
         // if we found close...
         if( next != std::string::npos ) {
            // the key is between prev and next
            std::string key = format.substr( prev + 1, (next - prev - 1) );

            auto val = args.find( key );
            bool replaced = true;
            if( val != args.end() ) {
               if( val->value().is_object() || val->value().is_array() ) {
                  if( minimize && (result.size() >= minimize_max_size)) {
                     replaced = false;
                  } else {
                     const auto max_length = minimize ? minimize_sub_max_size : std::numeric_limits<uint64_t>::max();
                     try {
                        // clean_append not needed as to_string is valid utf8
                        result += json::to_string( val->value(), fc::time_point::maximum(), max_length );
                     } catch (...) {
                        replaced = false;
                     }
                  }
               } else if( val->value().is_blob() ) {
                  if( minimize && val->value().get_blob().data.size() > minimize_sub_max_size ) {
                     replaced = false;
                  } else {
                     clean_append( result, val->value().as_string() );
                  }
               } else if( val->value().is_string() ) {
                  if( minimize && val->value().get_string().size() > minimize_sub_max_size ) {
                     auto sz = std::min( minimize_sub_max_size, minimize_max_size - result.size() );
                     clean_append( result, val->value().get_string(), 0, sz );
                     result += "...";
                  } else {
                     clean_append( result, val->value().get_string() );
                  }
               } else {
                  clean_append( result, val->value().as_string() );
               }
            } else {
               replaced = false;
            }
            if( !replaced ) {
               result += "${";
               clean_append( result, key );
               result += "}";
            }
            prev = next + 1;
            // find the next $
            next = format.find( '$', prev );
         } else {
            // we didn't find it.. continue to while...
         }
      } else {
         clean_append( result, format, prev, 1 );
         ++prev;
         next = format.find( '$', prev );
      }
   }
   return result;
}

   #ifdef __APPLE__
   #elif !defined(_MSC_VER)
   void to_variant( long long int s, variant& v ) { v = variant( int64_t(s) ); }
   void to_variant( unsigned long long int s, variant& v ) { v = variant( uint64_t(s)); }
   #endif

   namespace {

   /// The value of `v`, an int64, uint64, bool or null variant, in a type that holds every int64 and uint64.
   fc::int128 as_wide_integer( const variant& v )
   {
      return v.is_uint64() ? static_cast<fc::int128>(v.as_uint64()) : static_cast<fc::int128>(v.as_int64());
   }

   } // anonymous namespace

   bool operator == ( const variant& a, const variant& b )
   {
      if( a.is_string()  || b.is_string() ) return a.as_string() == b.as_string();
      if( a.is_double()  || b.is_double() ) return a.as_double() == b.as_double();
      if( a.is_int64()   || b.is_int64() )  return as_wide_integer(a) == as_wide_integer(b);
      if( a.is_uint64()  || b.is_uint64() ) return a.as_uint64() == b.as_uint64();
      if( a.is_array()   || b.is_array() )  return a.get_array() == b.get_array();
      return false;
   }

   bool operator != ( const variant& a, const variant& b )
   {
      return !( a == b );
   }

   bool operator ! ( const variant& a )
   {
      return !a.as_bool();
   }

   bool operator < ( const variant& a, const variant& b )
   {
      if( a.is_string()  || b.is_string() ) return a.as_string() < b.as_string();
      if( a.is_double()  || b.is_double() ) return a.as_double() < b.as_double();
      if( a.is_int64()   || b.is_int64() )  return as_wide_integer(a) < as_wide_integer(b);
      if( a.is_uint64()  || b.is_uint64() ) return a.as_uint64() < b.as_uint64();
      FC_ASSERT( false, "Invalid operation" );
   }

   bool operator > ( const variant& a, const variant& b )
   {
      if( a.is_string()  || b.is_string() ) return a.as_string() > b.as_string();
      if( a.is_double()  || b.is_double() ) return a.as_double() > b.as_double();
      if( a.is_int64()   || b.is_int64() )  return as_wide_integer(a) > as_wide_integer(b);
      if( a.is_uint64()  || b.is_uint64() ) return a.as_uint64() > b.as_uint64();
      FC_ASSERT( false, "Invalid operation" );
   }

   bool operator <= ( const variant& a, const variant& b )
   {
      if( a.is_string()  || b.is_string() ) return a.as_string() <= b.as_string();
      if( a.is_double()  || b.is_double() ) return a.as_double() <= b.as_double();
      if( a.is_int64()   || b.is_int64() )  return as_wide_integer(a) <= as_wide_integer(b);
      if( a.is_uint64()  || b.is_uint64() ) return a.as_uint64() <= b.as_uint64();
      FC_ASSERT( false, "Invalid operation" );
   }


   void to_json_stream( const variant& v, json_writer& w, uint32_t max_depth ) {
      // Walk the variant tree token-by-token directly into json_writer instead of
      // building a JSON string via fc::json::to_string and splicing it back in.  Mirrors
      // the compact (indent=0) form of fc::json::to_string for byte-identical output.
      FC_ASSERT( max_depth > 0, "to_json_stream: variant nesting exceeds max depth" );
      switch( v.get_type() ) {
         case variant::null_type:
            w.value_null();
            return;
         case variant::int64_type: {
            int64_t i = v.as_int64();
            if( i > json_integer_quote_magnitude || i < -json_integer_quote_magnitude ) {
               // Quote out-of-range integers so 64-bit JS clients don't lose precision.
               w.value_string( v.as_string() );
            } else {
               w.value_int64( i );
            }
            return;
         }
         case variant::uint64_type: {
            uint64_t i = v.as_uint64();
            if( i > static_cast<uint64_t>(json_integer_quote_magnitude) ) {
               w.value_string( v.as_string() );
            } else {
               w.value_uint64( i );
            }
            return;
         }
         case variant::int128_type:
         case variant::uint128_type:
         case variant::int256_type:
         case variant::uint256_type:
            // Always quoted; representation is a decimal string already.
            w.value_string( v.as_string() );
            return;
         case variant::double_type:
            // Quoted form matches fc::json::to_string's existing convention.
            w.value_string( v.as_string() );
            return;
         case variant::bool_type:
            w.value_bool( v.as_bool() );
            return;
         case variant::string_type:
         case variant::string_sso_type:
            w.value_string( v.get_string() );
            return;
         case variant::blob_type:
            // as_string() returns the base64-encoded form for blobs; matches the existing
            // fc::json::to_string blob handling.
            w.value_string( v.as_string() );
            return;
         case variant::array_type: {
            const variants& a = v.get_array();
            w.begin_array();
            for( const auto& e : a ) to_json_stream( e, w, max_depth - 1 );
            w.end_array();
            return;
         }
         case variant::object_type:
            to_json_stream( v.get_object(), w, max_depth - 1 );
            return;
         default:
            FC_THROW_EXCEPTION( fc::invalid_arg_exception, "Unsupported variant type: {}", std::to_string( v.get_type() ) );
      }
   }
} // namespace fc
