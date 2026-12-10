#pragma once
/**
 *  @file exception.hpp
 *  @brief Defines exception's used by fc
 */
#include <fc/log/logger.hpp>
#include <boost/core/typeinfo.hpp>
#include <boost/interprocess/exceptions.hpp>
#include <cassert>
#include <exception>
#include <functional>
#include <typeinfo>

namespace fc
{
   namespace detail { class exception_impl; }
   class json_writer;

   enum exception_code
   {
       /** for exceptions we threw that don't have an assigned code */
       unspecified_exception_code        = 0,
       unhandled_exception_code          = 1, ///< for unhandled 3rd party exceptions
       timeout_exception_code            = 2, ///< timeout exceptions
       file_not_found_exception_code     = 3,
       parse_error_exception_code        = 4,
       invalid_arg_exception_code        = 5,
       key_not_found_exception_code      = 6,
       bad_cast_exception_code           = 7,
       out_of_range_exception_code       = 8,
       canceled_exception_code           = 9,
       assert_exception_code             = 10,
       eof_exception_code                = 11,
       std_exception_code                = 13,
       invalid_operation_exception_code  = 14,
       unknown_host_exception_code       = 15,
       null_optional_code                = 16,
       udt_error_code                    = 17,
       aes_error_code                    = 18,
       overflow_code                     = 19,
       underflow_code                    = 20,
       divide_by_zero_code               = 21,
       unsupported_exception_code        = 22,
       ethereum_abi_decode_exception_code = 23
   };

   /**
    *  @brief Used to generate a useful error report when an exception is thrown.
    *  @ingroup serializable
    *
    *  At each level in the stack where the exception is caught and rethrown a
    *  new log_message is added to the exception.
    *
    *  exception's are designed to be serialized to a variant and
    *  deserialized from an variant.
    *
    *  @see FC_THROW_EXCEPTION
    *  @see FC_RETHROW_EXCEPTION
    *  @see FC_RETHROW_EXCEPTIONS
    */
   class exception : public std::exception
   {
      public:
         static constexpr fc::microseconds format_time_limit = fc::milliseconds( 10 ); // limit time spent formatting exceptions

         enum code_enum
         {
            code_value = unspecified_exception_code
         };

         explicit exception( int64_t code = unspecified_exception_code,
                             std::string_view name_value = "exception",
                             std::string_view what_value = "unspecified");
         exception( log_message&&, int64_t code = unspecified_exception_code,
                    std::string_view name_value = "exception",
                    std::string_view what_value = "unspecified");
         exception( log_messages&&, int64_t code = unspecified_exception_code,
                    std::string_view name_value = "exception",
                    std::string_view what_value = "unspecified");
         exception( const log_messages&,
                    int64_t code = unspecified_exception_code,
                    std::string_view name_value = "exception",
                    std::string_view what_value = "unspecified");
         exception( const exception& e );
         exception( exception&& e ) noexcept;
         virtual ~exception();

         const char*          name()const throw();
         int64_t              code()const throw();
         const char*          what()const noexcept override;

         /**
          *   @return a reference to log messages that have
          *   been added to this log.
          */
         const log_messages&  get_log()const;
         void                 append_log( log_message m );

         /**
          *   Generates a detailed string including file, line, method,
          *   and other information. Includes newlines.
          */
         std::string to_detail_string()const;

         /**
          *   Generates an error string with no newline
          */
         std::string to_string()const;

         /**
          *   Generates a user-friendly error report.
          */
         std::string top_message( )const;

         /**
          *  This is equivalent to:
          *  @code
          *   try { throwAsDynamic_exception(); }
          *   catch( ... ) { return std::current_exception(); }
          *  @endcode
          */
          virtual std::shared_ptr<exception> dynamic_copy_exception()const;

         /**
          *  Rethrows this exception preserving its dynamic type. A plain `throw *ptr;` on an
          *  `exception_ptr` slices the thrown object to fc::exception; derived types override
          *  this so catch sites can match on the original exception type. The assert fails (in
          *  debug builds) when a derived type is missing its override: the throw below would
          *  slice it to the static type of the most-derived class that does implement rethrow().
          */
         virtual void rethrow() const {
            assert(typeid(*this) == typeid(exception));
            throw *this;
         }

         friend void to_variant( const exception& e, variant& v );
         friend void from_variant( const variant& e, exception& ll );
         friend void to_json_stream( const exception& e, json_writer& w );

         exception& operator=( const exception& copy );
         exception& operator=( exception&& copy );
      protected:
         std::unique_ptr<detail::exception_impl> my;
   };

   void to_variant( const exception& e, variant& v );
   void from_variant( const variant& e, exception& ll );
   /// JSON shape mirrors `to_variant(exception)`: { code, name, message, stack: [log_messages...] }.
   void to_json_stream( const exception& e, json_writer& w );
   typedef std::shared_ptr<exception> exception_ptr;

   typedef std::optional<exception> oexception;


   /**
    *  @brief re-thrown whenever an unhandled exception is caught.
    *  @ingroup serializable
    *  Any exceptions thrown by 3rd party libraries that are not
    *  caught get wrapped in an unhandled_exception exception.
    *
    *  The original exception is captured as a std::exception_ptr
    *  which may be rethrown.  The std::exception_ptr does not
    *  propgate across process boundaries.
    */
   class unhandled_exception : public exception
   {
      public:
       enum code_enum {
          code_value = unhandled_exception_code,
       };
       unhandled_exception( log_message&& m, std::exception_ptr e = std::current_exception() );
       unhandled_exception( log_messages );
       unhandled_exception( const exception&  );

       std::exception_ptr get_inner_exception()const;

       std::shared_ptr<exception>   dynamic_copy_exception()const override;
       void rethrow() const override { assert(typeid(*this) == typeid(unhandled_exception)); throw *this; }
      private:
       std::exception_ptr _inner;
   };

   /**
    *  @brief wrapper for std::exception
    *
    *  The original exception is captured as a std::exception_ptr
    *  which may be rethrown.  The std::exception_ptr does not
    *  propgate across process boundaries.
    */
   class std_exception_wrapper : public exception
   {
      public:
       explicit std_exception_wrapper( log_message&& m,
                                       std::exception_ptr e = std::current_exception(),
                                       const std::string& name_value = "exception",
                                       const std::string& what_value = "unspecified");

       std::exception_ptr get_inner_exception()const;

       static std_exception_wrapper from_current_exception(const std::exception& e);

       std::shared_ptr<exception>   dynamic_copy_exception()const override;
       void rethrow() const override { assert(typeid(*this) == typeid(std_exception_wrapper)); throw *this; }
      private:
       std::exception_ptr _inner;
   };

   template<typename T>
   fc::exception_ptr copy_exception( T&& e )
   {
#if defined(_MSC_VER) && (_MSC_VER < 1700)
     return std::make_shared<unhandled_exception>( log_message(),
                                                   std::copy_exception(fc::forward<T>(e)) );
#else
     return std::make_shared<unhandled_exception>( log_message(),
                                                   std::make_exception_ptr(fc::forward<T>(e)) );
#endif
   }


#define FC_DECLARE_DERIVED_EXCEPTION( TYPE, BASE, CODE, WHAT ) \
   class TYPE : public BASE  \
   { \
      public: \
       enum code_enum { \
          code_value = CODE, \
       }; \
       explicit TYPE( int64_t code, const std::string& name_value, const std::string& what_value ) \
       :BASE( code, name_value, what_value ){} \
       explicit TYPE( fc::log_message&& m, int64_t code, const std::string& name_value, const std::string& what_value ) \
       :BASE( std::move(m), code, name_value, what_value ){} \
       explicit TYPE( fc::log_messages&& m, int64_t code, const std::string& name_value, const std::string& what_value )\
       :BASE( std::move(m), code, name_value, what_value ){}\
       explicit TYPE( const fc::log_messages& m, int64_t code, const std::string& name_value, const std::string& what_value )\
       :BASE( m, code, name_value, what_value ){}\
       TYPE( const std::string& what_value, const fc::log_messages& m ) \
       :BASE( m, CODE, BOOST_PP_STRINGIZE(TYPE), what_value ){} \
       TYPE( fc::log_message&& m ) \
       :BASE( std::move(m), CODE, BOOST_PP_STRINGIZE(TYPE), WHAT ){}\
       TYPE( fc::log_messages msgs ) \
       :BASE( std::move( msgs ), CODE, BOOST_PP_STRINGIZE(TYPE), WHAT ) {} \
       TYPE( const TYPE& c ) \
       :BASE(c){} \
       TYPE( const BASE& c ) \
       :BASE(c){} \
       TYPE():BASE(CODE, BOOST_PP_STRINGIZE(TYPE), WHAT){}\
       \
       std::shared_ptr<fc::exception> dynamic_copy_exception()const override\
       { return std::make_shared<TYPE>( *this ); } \
       void rethrow() const override { assert(typeid(*this) == typeid(TYPE)); throw *this; } \
   };

  #define FC_DECLARE_EXCEPTION( TYPE, CODE, WHAT ) \
      FC_DECLARE_DERIVED_EXCEPTION( TYPE, fc::exception, CODE, WHAT )

  FC_DECLARE_EXCEPTION( timeout_exception, timeout_exception_code, "Timeout" );
  FC_DECLARE_EXCEPTION( file_not_found_exception, file_not_found_exception_code, "File Not Found" );
  /**
   * @brief report's parse errors
   */
  FC_DECLARE_EXCEPTION( parse_error_exception, parse_error_exception_code, "Parse Error" );
  FC_DECLARE_EXCEPTION( invalid_arg_exception, invalid_arg_exception_code, "Invalid Argument" );
  /**
   * @brief reports when a key, guid, or other item is not found.
   */
  FC_DECLARE_EXCEPTION( key_not_found_exception, key_not_found_exception_code, "Key Not Found" );
  FC_DECLARE_EXCEPTION( bad_cast_exception, bad_cast_exception_code, "Bad Cast" );
  FC_DECLARE_EXCEPTION( out_of_range_exception, out_of_range_exception_code, "Out of Range" );

  /** @brief if an operation is unsupported or not valid this may be thrown */
  FC_DECLARE_EXCEPTION( invalid_operation_exception,
                        invalid_operation_exception_code,
                        "Invalid Operation" );
  /** @brief if an host name can not be resolved this may be thrown */
  FC_DECLARE_EXCEPTION( unknown_host_exception,
                         unknown_host_exception_code,
                         "Unknown Host" );

  /**
   *  @brief used to report a canceled Operation
   */
  FC_DECLARE_EXCEPTION( canceled_exception, canceled_exception_code, "Canceled" );
  /**
   *  @brief used inplace of assert() to report violations of pre conditions.
   */
  FC_DECLARE_EXCEPTION( assert_exception, assert_exception_code, "Assert Exception" );
  FC_DECLARE_EXCEPTION( eof_exception, eof_exception_code, "End Of File" );
  FC_DECLARE_EXCEPTION( null_optional, null_optional_code, "null optional" );
  FC_DECLARE_EXCEPTION( udt_exception, udt_error_code, "UDT error" );
  FC_DECLARE_EXCEPTION( aes_exception, aes_error_code, "AES error" );
  FC_DECLARE_EXCEPTION( overflow_exception, overflow_code, "Integer Overflow" );
  FC_DECLARE_EXCEPTION( underflow_exception, underflow_code, "Integer Underflow" );
  FC_DECLARE_EXCEPTION( divide_by_zero_exception, divide_by_zero_code, "Integer Divide By Zero" );
  FC_DECLARE_EXCEPTION( unsupported_exception, unsupported_exception_code, "Unsupported Operation" );
  FC_DECLARE_EXCEPTION( ethereum_abi_decode_exception, ethereum_abi_decode_exception_code, "Ethereum ABI Decode Error" );

  std::string except_str();

  void record_assert_trip(
     const char* filename,
     uint32_t lineno,
     const char* expr
     );

  extern const bool enable_record_assert_trip;
} // namespace fc

#if __APPLE__
    #define LIKELY(x)    __builtin_expect((long)!!(x), 1L)
    #define UNLIKELY(x)  __builtin_expect((long)!!(x), 0L)
#else
    #define LIKELY(x)   (x)
    #define UNLIKELY(x) (x)
#endif

/**
 *@brief: Workaround for varying preprocessing behavior between MSVC and gcc
 */
#define FC_EXPAND_MACRO( x ) x
/**
 *  @brief Checks a condition and throws an assert_exception if the test is FALSE
 */
#define FC_ASSERT_VAL( TEST ) \
  FC_EXPAND_MACRO( \
    FC_MULTILINE_MACRO_BEGIN \
      if( UNLIKELY(!(TEST)) ) \
      {                                                                      \
        if( fc::enable_record_assert_trip )                                  \
           fc::record_assert_trip( __FILE__, __LINE__, #TEST );              \
        FC_THROW_EXCEPTION( fc::assert_exception, #TEST );                   \
      }                                                                      \
    FC_MULTILINE_MACRO_END \
  )

#define FC_ASSERT_FMT( TEST, FORMAT, ... ) \
  FC_EXPAND_MACRO( \
    FC_MULTILINE_MACRO_BEGIN \
      if( UNLIKELY(!(TEST)) ) \
      {                                                                      \
        if( fc::enable_record_assert_trip )                                  \
           fc::record_assert_trip( __FILE__, __LINE__, #TEST );              \
        FC_THROW_EXCEPTION( fc::assert_exception, #TEST ": " FORMAT, ##__VA_ARGS__ ); \
      }                                                                      \
    FC_MULTILINE_MACRO_END \
  )

#define FC_ASSERT_1(TEST, ...) \
  FC_ASSERT_FMT(TEST, __VA_ARGS__)

#define FC_ASSERT_(TEST, ...) \
  FC_ASSERT_VAL(TEST)

#define FC_ASSERT_DISPATCH(TEST, HAS_ARGS, ...) \
  FC_ASSERT_##HAS_ARGS(TEST, __VA_ARGS__)

#define FC_ASSERT(TEST, ...) \
  FC_ASSERT_DISPATCH(TEST, __VA_OPT__(1), __VA_ARGS__)

#define FC_CAPTURE_AND_THROW( EXCEPTION_TYPE, FORMAT, ... ) \
  FC_MULTILINE_MACRO_BEGIN \
    throw EXCEPTION_TYPE( FC_LOG_MESSAGE( error, FORMAT, ##__VA_ARGS__ ) ); \
  FC_MULTILINE_MACRO_END

//#define FC_THROW( FORMAT, ... )
// FC_INDIRECT_EXPAND workas around a bug in Visual C++ variadic macro processing that prevents it
// from separating __VA_ARGS__ into separate tokens
#define FC_INDIRECT_EXPAND(MACRO, ARGS) MACRO ARGS
#define FC_THROW(  ... ) \
  FC_MULTILINE_MACRO_BEGIN \
    throw fc::exception( FC_INDIRECT_EXPAND(FC_LOG_MESSAGE, ( error, __VA_ARGS__ )) );  \
  FC_MULTILINE_MACRO_END

#define FC_EXCEPTION( EXCEPTION_TYPE, FORMAT, ... ) \
    EXCEPTION_TYPE( FC_LOG_MESSAGE( error, FORMAT, ##__VA_ARGS__ ) )
/**
 *  @def FC_THROW_EXCEPTION( EXCEPTION, FORMAT, ... )
 *  @param EXCEPTION a class in the Phoenix::Athena::API namespace that inherits
 *  @param format - a const char* string with "${keys}"
 */
#define FC_THROW_EXCEPTION( EXCEPTION, FORMAT, ... ) \
  FC_MULTILINE_MACRO_BEGIN \
    throw EXCEPTION( FC_LOG_MESSAGE( error, FORMAT, ##__VA_ARGS__ ) ); \
  FC_MULTILINE_MACRO_END

/**
 *  @def FC_RETHROW_EXCEPTION(ER,LOG_LEVEL,FORMAT,...)
 *  @brief Appends a log_message to the exception ER and rethrows it.
 */
#define FC_RETHROW_EXCEPTION( ER, LOG_LEVEL, FORMAT, ... ) \
  FC_MULTILINE_MACRO_BEGIN \
    ER.append_log( FC_LOG_MESSAGE( LOG_LEVEL, FORMAT, ##__VA_ARGS__ ) ); \
    throw; \
  FC_MULTILINE_MACRO_END

#define FC_LOG_AND_RETHROW( )  \
   catch( const boost::interprocess::bad_alloc& ) {\
      throw;\
   } catch( fc::exception& er ) { \
      wlog( "{}", er.to_detail_string() ); \
      FC_RETHROW_EXCEPTION( er, warn, "rethrow" ); \
   } catch( const std::exception& e ) {  \
      fc::std_exception_wrapper sew( \
                FC_LOG_MESSAGE( warn, "rethrow {}: ", e.what()), \
                std::current_exception(), \
                BOOST_CORE_TYPEID(e).name(), \
                e.what() ) ; \
      wlog( "{}", sew.to_detail_string() ); \
      throw sew;\
   } catch( ... ) {  \
      fc::unhandled_exception e( \
                FC_LOG_MESSAGE( warn, "rethrow"), \
                std::current_exception() ); \
      wlog( "{}", e.to_detail_string() ); \
      throw e; \
   }

#define FC_CAPTURE_LOG_AND_RETHROW( FORMAT, ... )  \
   catch( const boost::interprocess::bad_alloc& ) {\
      throw;\
   } catch( fc::exception& er ) { \
      wlog( FORMAT " : {}", ##__VA_ARGS__, er.to_detail_string() ); \
      FC_RETHROW_EXCEPTION( er, warn, "rethrow: " FORMAT, ##__VA_ARGS__ ); \
   } catch( const std::exception& e ) {  \
      fc::std_exception_wrapper sew( \
                FC_LOG_MESSAGE( warn, "rethrow: " FORMAT " : {}", ##__VA_ARGS__, e.what()), \
                std::current_exception(), \
                BOOST_CORE_TYPEID(e).name(), \
                e.what() ) ; \
      wlog( "{}", sew.to_detail_string() ); \
      throw sew;\
   } catch( ... ) {  \
      fc::unhandled_exception e( \
                FC_LOG_MESSAGE( warn, "rethrow: " FORMAT, ##__VA_ARGS__ ), \
                std::current_exception() ); \
      wlog( "{}", e.to_detail_string() ); \
      throw e; \
   }

/// Log ordinary failures while allowing shared-memory allocation failures to propagate.
#define FC_LOG_AND_DROP( FORMAT, ... ) \
   catch( const boost::interprocess::bad_alloc& ) { \
      throw; \
   } FC_DETAIL_LOG_AND_DROP( FORMAT, ##__VA_ARGS__ )

/// Preserve the fail-fast allocation policy in a noexcept cleanup operation.
#define FC_LOG_AND_DROP_NOEXCEPT( FORMAT, ... ) \
   catch( const boost::interprocess::bad_alloc& ) { \
      std::terminate(); \
   } FC_DETAIL_LOG_AND_DROP( FORMAT, ##__VA_ARGS__ )

/// Common logging handlers; callers decide how to handle interprocess allocation failures.
#define FC_DETAIL_LOG_AND_DROP( FORMAT, ... ) \
   catch( fc::exception& er ) { \
      wlog( FORMAT " {}", ##__VA_ARGS__, er.to_detail_string() ); \
   } catch( const std::exception& e ) {  \
      fc::std_exception_wrapper sew( \
                FC_LOG_MESSAGE( warn, "rethrow {}: " FORMAT, e.what(), ##__VA_ARGS__ ), \
                std::current_exception(), \
                BOOST_CORE_TYPEID(e).name(), \
                e.what() ) ; \
      wlog( "{}", sew.to_detail_string() ); \
   } catch( ... ) {  \
      fc::unhandled_exception e( \
                FC_LOG_MESSAGE( warn, "rethrow " FORMAT, ##__VA_ARGS__ ), \
                std::current_exception() ); \
      wlog( "{}", e.to_detail_string() ); \
   }

/**
 *  @def FC_RETHROW_EXCEPTIONS(LOG_LEVEL,FORMAT,...)
 *  @brief  Catchs all exception's, std::exceptions, and ... and rethrows them after
 *   appending the provided log message.
 */
#define FC_RETHROW_EXCEPTIONS( LOG_LEVEL, FORMAT, ... ) \
   catch( const boost::interprocess::bad_alloc& ) {\
      throw;\
   } catch( fc::exception& er ) { \
      FC_RETHROW_EXCEPTION( er, LOG_LEVEL, FORMAT, ##__VA_ARGS__ ); \
   } catch( const std::exception& e ) {  \
      fc::std_exception_wrapper sew( \
                FC_LOG_MESSAGE( LOG_LEVEL, "{}: " FORMAT, e.what(), ##__VA_ARGS__), \
                std::current_exception(), \
                BOOST_CORE_TYPEID(e).name(), \
                e.what() ); \
                throw sew;\
   } catch( ... ) {  \
      throw fc::unhandled_exception( \
                FC_LOG_MESSAGE( LOG_LEVEL, FORMAT, ##__VA_ARGS__), \
                std::current_exception() ); \
   }

#define FC_CAPTURE_AND_RETHROW( FORMAT, ... ) \
   catch( const boost::interprocess::bad_alloc& ) {\
      throw;\
   } catch( fc::exception& er ) { \
      FC_RETHROW_EXCEPTION( er, warn, FORMAT, ##__VA_ARGS__ ); \
   } catch( const std::exception& e ) {  \
      fc::std_exception_wrapper sew( \
                FC_LOG_MESSAGE( warn, "{}: " FORMAT, e.what(), ##__VA_ARGS__), \
                std::current_exception(), \
                BOOST_CORE_TYPEID(e).name(), \
                e.what() ); \
                throw sew;\
   } catch( ... ) {  \
      throw fc::unhandled_exception( \
                FC_LOG_MESSAGE( warn, FORMAT, ##__VA_ARGS__), \
                std::current_exception() ); \
   }

#define FC_CHECK_DEADLINE( DEADLINE) \
  FC_MULTILINE_MACRO_BEGIN \
    if( DEADLINE < fc::time_point::maximum() && DEADLINE < fc::time_point::now() ) { \
       auto log_mgs = FC_LOG_MESSAGE( error, "deadline {} exceeded by {}us ", DEADLINE, (fc::time_point::now() - DEADLINE) );\
       auto msg = log_mgs.get_limited_message(); \
       throw fc::timeout_exception( std::move( log_mgs ), fc::timeout_exception_code, "timeout_exception", std::move( msg ) ); \
    } \
  FC_MULTILINE_MACRO_END
