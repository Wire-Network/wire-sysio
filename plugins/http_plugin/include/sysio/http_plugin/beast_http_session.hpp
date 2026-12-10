#pragma once

#include <sysio/http_plugin/common.hpp>
#include <sysio/http_plugin/api_category.hpp>
#include <sysio/http_plugin/bounded_file_body.hpp>

#include <fc/io/json.hpp>
#include <fc/time.hpp>

#include <boost/iostreams/device/array.hpp>
#include <boost/iostreams/stream.hpp>

#include <memory>
#include <string>
#include <charconv>
#include <utility>

namespace sysio {

using std::chrono::steady_clock;


//------------------------------------------------------------------------------
// fail()
//  this function is generally reserved in the case of a severe error which results
//  in immediate termination of the session, with no response sent back to the client
void fail(beast::error_code ec, char const* what, fc::logger& logger) {
   fc_elog(logger, "closing connection, {}: {}", what, ec.message());
}


bool allow_host(const std::string& host_str, tcp::socket& socket,
                const http_plugin_state& plugin_state) {

   auto& lowest_layer = beast::get_lowest_layer(socket);
   auto local_endpoint = lowest_layer.local_endpoint();
   if(host_str.empty() || !host_is_valid(plugin_state,
                                         host_str,
                                         local_endpoint.address())) {
      return false;
   }

   return true;
}

// Handle HTTP connection using boost::beast for TCP communication
// Subclasses of this class (plain_session, ssl_session (now removed), etc.)
// T can be request or response or anything serializable to boost iostreams
template<typename T>
std::string to_log_string(const T& req, size_t max_size = 1024) {
   assert( max_size > 4 );
   std::string buffer( max_size, '\0' );
   try {
      boost::iostreams::array_sink sink( buffer.data(), buffer.size() );
      boost::iostreams::stream stream( sink );
      stream << req;
   } catch (...) {}
   buffer.resize( std::strlen( buffer.data() ) );
   if( buffer.size() == max_size ) {
      buffer[max_size - 3] = '.';
      buffer[max_size - 2] = '.';
      buffer[max_size - 1] = '.';
   }
   std::replace_if( buffer.begin(), buffer.end(), []( unsigned char c ) { return c == '\r' || c == '\n'; }, ' ' );
   return buffer;
}

/// An HTTP session over a TCP or a unix socket. At most one asynchronous socket operation is outstanding, and whoever
/// starts one must leave the socket and messages alone afterwards, as its completion may already be running on an http
/// thread. The completion handlers run on a per-session strand, which serializes them with the body deadline, the one
/// other party that touches the socket while a read is outstanding.
template <class Socket>
class beast_http_session : public detail::abstract_conn,
                           public std::enable_shared_from_this<beast_http_session<Socket>> {

   std::shared_ptr<http_plugin_state> plugin_state_;
   Socket             socket_;
   api_category_set   categories_;
   beast::flat_buffer buffer_;

   // time points for timeout measurement and perf metrics
   steady_clock::time_point session_begin_, read_begin_, handle_begin_, write_begin_;
   uint64_t read_time_us_ = 0, handle_time_us_ = 0, write_time_us_ = 0;

   // HTTP parser object
   std::optional<http::request_parser<http::string_body>> req_parser_;

   // HTTP response object
   std::optional<http::response<http::string_body>> res_;

   // HTTP file response object (for send_file_response); bounded_file_body so Range
   // responses stop at the end of the requested range instead of running to EOF
   std::optional<http::response<bounded_file_body>> file_res_;

   std::string remote_endpoint_;
   std::string local_address_;

   // Store the last request's fields for header access by raw handlers
   http::fields last_request_fields_;

   // whether response should be sent back to client when an exception occurs
   bool is_send_exception_response_ = true;

   enum class continue_state_t { none, read_body, reject };
   continue_state_t continue_state_ { continue_state_t::none };

   /// Bytes reserved against bytes_in_flight for the body of the request being read.
   size_t body_reservation_ = 0;

   /// What a deadline waits for.
   enum class transfer_t { request_body, response };

   /// Runs every completion handler of the session, and the deadline's.
   boost::asio::strand<typename Socket::executor_type> strand_;
   /// Closes the connection when a request body does not arrive, or a response is not written, in time; see
   /// transfer_timeout().
   boost::asio::steady_timer deadline_timer_;
   /// Advances when a deadline starts or stops, so a deadline's handler that was already queued when its deadline
   /// stopped can tell it is stale. Touched only on the strand.
   uint64_t deadline_generation_ = 0;
   /// A deadline expired and closed the connection. Touched only on the strand.
   bool timed_out_ = false;

   template<
         class Body, class Allocator>
   void
   handle_request(http::request<Body, http::basic_fields<Allocator>>&& req,
                  detail::request_body_reservation reservation) {
      res_->version(req.version());
      res_->set(http::field::content_type, "application/json");
      res_->keep_alive(req.keep_alive());
      if(plugin_state_->server_header.size())
         res_->set(http::field::server, plugin_state_->server_header);

      // Request path must be absolute and not contain "..".
      if(req.target().empty() || req.target()[0] != '/' || req.target().find("..") != beast::string_view::npos) {
         fc_dlog( plugin_state_->get_logger(), "Return bad_reqest: {}", req.target() );
         error_results results{static_cast<uint16_t>(http::status::bad_request), "Illegal request-target"};
         send_response( fc::json::to_string( results, fc::time_point::maximum() ),
                        static_cast<unsigned int>(http::status::bad_request) );
         return;
      }

      try {
         if(!allow_host(req)) {
            fc_dlog( plugin_state_->get_logger(), "bad host: {}", req["host"]);
            error_results results{static_cast<uint16_t>(http::status::bad_request), "Disallowed HTTP HOST header in the request"};
            send_response( fc::json::to_string( results, fc::time_point::maximum() ),
                        static_cast<unsigned int>(http::status::bad_request) );
            return;
         }

         if(!plugin_state_->access_control_allow_origin.empty()) {
            res_->set("Access-Control-Allow-Origin", plugin_state_->access_control_allow_origin);
         }
         if(!plugin_state_->access_control_allow_headers.empty()) {
            res_->set("Access-Control-Allow-Headers", plugin_state_->access_control_allow_headers);
         }
         if(!plugin_state_->access_control_max_age.empty()) {
            res_->set("Access-Control-Max-Age", plugin_state_->access_control_max_age);
         }
         if(plugin_state_->access_control_allow_credentials) {
            res_->set("Access-Control-Allow-Credentials", "true");
         }

         // Respond to options request
         if(req.method() == http::verb::options) {
            send_response("{}", static_cast<unsigned int>(http::status::ok));
            return;
         }

         fc_dlog( plugin_state_->get_logger(), "Request: {} {}",
                  remote_endpoint_, to_log_string(req) );

         std::string resource = std::string(req.target());
         // look for the URL handler to handle this resource - check the streaming map
         // first since it's the smaller of the two during migration; both maps share
         // the URL keyspace and registration asserts disjointness.
         auto stream_itr = plugin_state_->url_handlers_stream.find(resource);
         auto handler_itr = plugin_state_->url_handlers.find(resource);
         if(stream_itr != plugin_state_->url_handlers_stream.end() && categories_.contains(stream_itr->second.category)) {
            fc_tlog(plugin_state_->get_logger(), "resource (stream): {}", resource);
            std::string body = std::move(req.body());
            // Streaming responses are always application/json - the json_writer output
            // is the response body verbatim, no plaintext / json_raw distinction.
            set_content_type_header(http_content_type::json);

            if (plugin_state_->update_metrics)
               plugin_state_->update_metrics({resource});

            stream_itr->second.fn(this->shared_from_this(),
                                  std::move(resource),
                                  std::move(body),
                                  make_http_stream_response_handler(*plugin_state_, this->shared_from_this(),
                                                                    stream_itr->second.response_policy),
                                  std::move(reservation));
         } else if(handler_itr != plugin_state_->url_handlers.end() && categories_.contains(handler_itr->second.category)) {
            fc_tlog(plugin_state_->get_logger(), "resource: {}", resource);
            std::string body = std::move(req.body());
            auto content_type = handler_itr->second.content_type;
            set_content_type_header(content_type);

            if (plugin_state_->update_metrics)
               plugin_state_->update_metrics({resource});

            handler_itr->second.fn(this->shared_from_this(),
                                std::move(resource),
                                std::move(body),
                                make_http_response_handler(*plugin_state_, this->shared_from_this(), content_type,
                                                           handler_itr->second.response_policy),
                                std::move(reservation));
         } else if (resource == "/v1/node/get_supported_apis") {
            http_plugin::get_supported_apis_result result;
            for (const auto& handler : plugin_state_->url_handlers) {
               if (categories_.contains(handler.second.category))
                  result.apis.push_back(handler.first);
            }
            for (const auto& handler : plugin_state_->url_handlers_stream) {
               if (categories_.contains(handler.second.category))
                  result.apis.push_back(handler.first);
            }
            send_response(fc::json::to_string(fc::variant(result), fc::time_point::maximum()), 200);
         } else {
            fc_dlog( plugin_state_->get_logger(), "404 - not found: {}", resource );
            error_results results{static_cast<uint16_t>(http::status::not_found), "Not Found",
                                  error_results::error_info( fc::exception( FC_LOG_MESSAGE( error, "Unknown Endpoint" ) ),
                                                             http_plugin::verbose_errors() )};
            send_response( fc::json::to_string( results, fc::time_point::maximum() ),
                           static_cast<unsigned int>(http::status::not_found) );
         }
      } catch(...) {
         handle_exception();
      }
   }

private:
   void send_100_continue_response(bool do_continue) {
      auto res = std::make_shared<http::response<http::empty_body>>();
         
      res->version(11);
      if (do_continue) {
         res->result(http::status::continue_);
         continue_state_ = continue_state_t::read_body;   // after sending the continue response, just read the body with the same parser
      } else {
         res->result(http::status::unauthorized);
         continue_state_ = continue_state_t::reject;
      }
      res->set(http::field::server, plugin_state_->server_header);
      
      http::async_write(
         socket_,
         *res,
         boost::asio::bind_executor(strand_,
            [self = this->shared_from_this(), res](beast::error_code ec, std::size_t bytes_transferred) {
               self->on_write(ec, bytes_transferred, false);
            }));
   }

   /// Bytes the body of the request being read can occupy in the parser: its declared Content-Length, which beast
   /// reserves as soon as the body starts, or max-body-size for a chunked body, which grows as chunks arrive. Zero for
   /// a request without a body. Valid once the header is read.
   size_t request_body_size() const {
      if (req_parser_->chunked())
         return plugin_state_->max_body_size;
      return req_parser_->content_length().value_or(0);
   }

   /// Release the reservation for the request being read, if any.
   void release_request_body() {
      if (body_reservation_ != 0)
         plugin_state_->release_bytes_in_flight(std::exchange(body_reservation_, 0));
   }

   /// Start the deadline for the `transfer` of `size` bytes about to begin; see transfer_timeout(). Runs on the strand.
   void start_deadline(transfer_t transfer, size_t size) {
      const uint64_t generation = ++deadline_generation_;
      deadline_timer_.expires_after(transfer_timeout(size));
      deadline_timer_.async_wait(
         [weak_self = this->weak_from_this(), generation, transfer, size](const beast::error_code& ec) {
            if (ec)
               return; // cancelled: the transfer finished, or the session is gone
            if (auto self = weak_self.lock())
               self->on_deadline(generation, transfer, size);
         });
   }

   /// The transfer is over, whatever its outcome. Runs on the strand.
   void stop_deadline() {
      ++deadline_generation_;
      deadline_timer_.cancel();
   }

   /// The deadline `generation` for the `transfer` of `size` bytes expired: unless it stopped first, release the
   /// request body's reservation, if any, and close the connection. Runs on the strand, where the transfer's completion
   /// cannot run concurrently, so closing the socket only aborts the transfer, whose completion releases what it holds.
   void on_deadline(uint64_t generation, transfer_t transfer, size_t size) {
      if (generation != deadline_generation_)
         return;
      ++deadline_generation_;
      timed_out_ = true;
      fc_dlog(plugin_state_->get_logger(), "closing connection to {}, {} of {} bytes not transferred within {} ms",
              remote_endpoint_, magic_enum::enum_name(transfer), size,
              std::chrono::duration_cast<std::chrono::milliseconds>(transfer_timeout(size)).count());
      release_request_body();
      do_eof();
   }

   /// Write `message`, counting `size` bytes against bytes_in_flight until the write completes, under the deadline for
   /// a response of `size` bytes; then `on_written(ec, bytes_transferred)` runs on the strand. The write starts on the
   /// strand, where its deadline runs. The caller must leave the socket and `message` alone afterwards.
   template <typename Message, typename OnWritten>
   void write_response(Message& message, size_t size, OnWritten&& on_written) {
      plugin_state_->account_response_bytes(size);
      boost::asio::dispatch(strand_, [self = this->shared_from_this(), &message, size,
                                      on_written = std::forward<OnWritten>(on_written)]() mutable {
         self->start_deadline(transfer_t::response, size);
         http::async_write(
            self->socket_, message,
            boost::asio::bind_executor(self->strand_, [self, size, on_written = std::move(on_written)](
                                                         beast::error_code ec, std::size_t transferred) mutable {
               self->stop_deadline();
               self->plugin_state_->release_bytes_in_flight(size);
               on_written(ec, transferred);
            }));
      });
   }

public:

   /// @copydoc detail::abstract_conn::set_content_type_header
   virtual void set_content_type_header(http_content_type content_type) final {
      switch (content_type) {
         case http_content_type::plaintext:
            res_->set(http::field::content_type, "text/plain");
            break;

         case http_content_type::json:
         default:
            res_->set(http::field::content_type, "application/json");
      }
   }

   virtual void send_busy_response(std::string&& what) final {
      error_results::error_info ei;
      ei.code = static_cast<int64_t>(http::status::service_unavailable);
      ei.name = "Busy";
      ei.what = std::move(what);
      error_results results{static_cast<uint16_t>(http::status::service_unavailable), "Busy", ei};
      set_content_type_header(http_content_type::json);
      send_response(fc::json::to_string(results, fc::time_point::maximum()),
                    static_cast<unsigned int>(http::status::service_unavailable) );
   }
   
   virtual std::string verify_max_bytes_in_flight(size_t extra_bytes) final {
      return plugin_state_->verify_max_bytes_in_flight(extra_bytes);
   }

   virtual std::string verify_max_requests_in_flight() final {
      if(plugin_state_->max_requests_in_flight < 0)
         return {};

      auto requests_in_flight_num = plugin_state_->requests_in_flight.load();
      if(requests_in_flight_num > plugin_state_->max_requests_in_flight) {
         fc_dlog(plugin_state_->get_logger(), "503 - too many requests in flight: {}", requests_in_flight_num);
         return "Too many requests in flight: " + std::to_string( requests_in_flight_num );
      }
      return {};
   }

public:
   // shared_from_this() requires default constructor
   beast_http_session() = default;

   beast_http_session(Socket&& socket, std::shared_ptr<http_plugin_state> plugin_state, std::string remote_endpoint,
                      api_category_set categories, const std::string& local_address)
       : plugin_state_(std::move(plugin_state)), socket_(std::move(socket)), categories_(categories),
         remote_endpoint_(std::move(remote_endpoint)), local_address_(local_address),
         strand_(boost::asio::make_strand(socket_.get_executor())), deadline_timer_(strand_) {
      plugin_state_->requests_in_flight += 1;
      req_parser_.emplace();
      req_parser_->body_limit(plugin_state_->max_body_size);
      res_.emplace();

      session_begin_ = steady_clock::now();
      read_time_us_ = handle_time_us_ = write_time_us_ = 0;

      // default to true
      is_send_exception_response_ = true;
   }

   virtual ~beast_http_session() {
      is_send_exception_response_ = false;
      release_request_body();
      plugin_state_->requests_in_flight -= 1;
      if(plugin_state_->get_logger().is_enabled(fc::log_level::all)) {
         auto session_time = steady_clock::now() - session_begin_;
         auto session_time_us = std::chrono::duration_cast<std::chrono::microseconds>(session_time).count();
         fc_tlog(plugin_state_->get_logger(), "session time    {}", session_time_us);
         fc_tlog(plugin_state_->get_logger(), "        read    {}", read_time_us_);
         fc_tlog(plugin_state_->get_logger(), "        handle  {}", handle_time_us_);
         fc_tlog(plugin_state_->get_logger(), "        write   {}", write_time_us_);
      }
   }

   void do_read_header() {
      read_begin_ = steady_clock::now();

      // Read a request
      http::async_read_header(
            socket_,
            buffer_,
            *req_parser_,
            boost::asio::bind_executor(strand_,
               [self = this->shared_from_this()](beast::error_code ec, std::size_t bytes_transferred) {
                  self->on_read_header(ec, bytes_transferred);
               }));
   }

   void on_read_header(beast::error_code ec, std::size_t /* bytes_transferred */) {
      if(ec) {
         // See on_read comment below
         if(ec == http::error::end_of_stream || ec == asio::error::connection_reset)
            return do_eof();

         return fail(ec, "read_header", plugin_state_->get_logger());
      }

      // Admit the body against the budget before reading any of it, since the parser holds it all until it is complete.
      if (const size_t body_size = request_body_size(); body_size > 0) {
         if (auto error_str = plugin_state_->try_reserve_request_body(body_size); !error_str.empty()) {
            res_->keep_alive(false); // the body stays unread, so the connection cannot carry another request
            send_busy_response(std::move(error_str));
            return;
         }
         body_reservation_ = body_size;
         start_deadline(transfer_t::request_body, body_size);
      }

      // Check for the Expect field value
      if (req_parser_->get()[http::field::expect] == "100-continue") {
         bool do_continue = true;
         auto sv = req_parser_->get()[http::field::content_length];
         if (uint64_t sz; !sv.empty() && std::from_chars(sv.data(), sv.data() + sv.size(), sz).ec == std::errc() &&
             sz > plugin_state_->max_body_size) {
            do_continue = false;
         }
         send_100_continue_response(do_continue);
         return;
      }

      // Read the rest of the message.
      do_read();
   }

   void do_read() {
      // Read a request
      http::async_read(
            socket_,
            buffer_,
            *req_parser_,
            boost::asio::bind_executor(strand_,
               [self = this->shared_from_this()](beast::error_code ec, std::size_t bytes_transferred) {
                  self->on_read(ec, bytes_transferred);
               }));
   }

   void on_read(beast::error_code ec, std::size_t /* bytes_transferred */) {
      stop_deadline();
      if (timed_out_)
         return; // on_deadline() released the body and closed the connection, even if the read finished meanwhile

      if(ec) {
         // By default, http_plugin runs in keep_alive mode (persistent connections)
         // hence respecting the http 1.1 standard. So after sending a response, we wait
         // on another read. If the client disconnects, we may get
         // http::error::end_of_stream or asio::error::connection_reset.
         if(ec == http::error::end_of_stream || ec == asio::error::connection_reset)
            return do_eof();

         return fail(ec, "read", plugin_state_->get_logger());
      }

      auto req = req_parser_->release();

      handle_begin_ = steady_clock::now();
      auto dt = handle_begin_ - read_begin_;
      read_time_us_ += std::chrono::duration_cast<std::chrono::microseconds>(dt).count();

      // Store request fields for potential raw handler access
      last_request_fields_ = req.base();

      // Pass on the existing reservation, returning any unused allowance for a chunked body.
      detail::request_body_reservation reservation{plugin_state_, std::exchange(body_reservation_, 0)};
      reservation.shrink_to(req.body().size());
      handle_request(std::move(req), std::move(reservation));
   }

   void on_write(beast::error_code ec,
                 std::size_t bytes_transferred,
                 bool close) {
      boost::ignore_unused(bytes_transferred);

      if (timed_out_)
         return; // a deadline closed the connection: the body's while a 100 Continue was written, or the response's
      if(ec) {
         return fail(ec, "write", plugin_state_->get_logger());
      }

      auto dt = steady_clock::now() - write_begin_;
      write_time_us_ += std::chrono::duration_cast<std::chrono::microseconds>(dt).count();

      if(close) {
         // This means we should close the connection, usually because
         // the response indicated the "Connection: close" semantic.
         return do_eof();
      }

      // create a new response object
      res_.emplace();

      switch(continue_state_) {
      case continue_state_t::read_body:
         // just sent "100-continue" response - now read the body with same parser
         continue_state_ = continue_state_t::none;
         do_read();
         break;
         
      case continue_state_t::reject:
         // request body too large. After issuing 401 response, close connection
         continue_state_ = continue_state_t::none;
         stop_deadline();
         do_eof();
         break;
         
      default:
         assert(continue_state_ == continue_state_t::none);
         
         // create a new parser to clear state
         req_parser_.emplace();
         req_parser_->body_limit(plugin_state_->max_body_size);

         // Read another request
         do_read_header();
         break;
      }
   }

   /// Log the exception being handled; the first report on a connection is also sent as a 500, after which the
   /// connection closes. Call only from a catch block, before the request is answered, as the caller's last use of the
   /// connection.
   virtual void handle_exception() final {
      std::string err_str;
      try {
         try {
            throw;
         } catch(const fc::exception& e) {
            err_str = e.to_detail_string();
            fc_elog(plugin_state_->get_logger(), "fc::exception: {}", err_str);
            if( is_send_exception_response_ ) {
               error_results results{static_cast<uint16_t>(http::status::internal_server_error),
                                     "Internal Service Error",
                                     error_results::error_info( e, http_plugin::verbose_errors() )};
               err_str = fc::json::to_string( results, fc::time_point::now().safe_add(plugin_state_->max_response_time) );
            }
         } catch(std::exception& e) {
            err_str = e.what();
            fc_elog(plugin_state_->get_logger(), "std::exception: {}", err_str);
            if( is_send_exception_response_ ) {
               error_results results{static_cast<uint16_t>(http::status::internal_server_error),
                                     "Internal Service Error",
                                     error_results::error_info( fc::exception( FC_LOG_MESSAGE( error, "{}", err_str ) ),
                                                                http_plugin::verbose_errors() )};
               err_str = fc::json::to_string( results, fc::time_point::now().safe_add(plugin_state_->max_response_time) );
            }
         } catch(...) {
            err_str = "Unknown exception";
            fc_elog(plugin_state_->get_logger(), "{}", err_str);
            if( is_send_exception_response_ ) {
               error_results results{static_cast<uint16_t>(http::status::internal_server_error),
                                     "Internal Service Error",
                                     error_results::error_info(
                                           fc::exception( FC_LOG_MESSAGE( error, "{}", err_str ) ),
                                           http_plugin::verbose_errors() )};
               err_str = fc::json::to_string( results, fc::time_point::maximum() );
            }
         }
      } catch (fc::timeout_exception& e) {
         fc_elog( plugin_state_->get_logger(), "Timeout exception {} attempting to handle exception: {}", e.to_detail_string(), err_str );
         err_str = R"xxx({"message": "Internal Server Error"})xxx";
      } catch (...) {
         fc_elog( plugin_state_->get_logger(), "Exception attempting to handle exception: {}", err_str );
         err_str = R"xxx({"message": "Internal Server Error"})xxx";
      }


      if(is_send_exception_response_) {
         is_send_exception_response_ = false; // at most one exception response per session
         set_content_type_header(http_content_type::json);
         res_->keep_alive(false);
         if (!plugin_state_->server_header.empty())
            res_->set(http::field::server, plugin_state_->server_header);

         // keep_alive is false, so the write completion closes the connection
         send_response(std::move(err_str), static_cast<unsigned int>(http::status::internal_server_error));
      }
   }

   virtual std::string get_request_header(std::string_view field_name) const final {
      return std::string(last_request_fields_[field_name]);
   }

   virtual void send_file_response(const std::filesystem::path& file_path,
                                   unsigned int code,
                                   std::string_view content_type,
                                   std::optional<std::pair<uint64_t,uint64_t>> byte_range = {}) final {
      beast::error_code ec;
      bounded_file_body::value_type body;
      body.open(file_path.c_str(), beast::file_mode::scan, ec);
      if (ec) {
         error_results results{404, "File not found"};
         send_response(fc::json::to_string(results, fc::time_point::maximum()), 404);
         return;
      }

      auto const file_size = body.size();

      // Clamp the range and compute the exact payload length before anything is committed: the
      // in-flight accounting below must track what will actually be sent, not the raw request (a
      // Range like bytes=1-18446744073709551615 must neither inflate bytes_in_flight nor overflow
      // the length computation), and admission control must see the same number.
      uint64_t range_start = 0;
      uint64_t range_end   = 0;
      uint64_t payload_len = file_size;
      if (byte_range) {
         range_start = byte_range->first;
         range_end   = byte_range->second;
         if (range_end >= file_size)
            range_end = file_size - 1;
         if (file_size == 0 || range_start > range_end) {
            error_results results{416, "Range Not Satisfiable"};
            send_response(fc::json::to_string(results, fc::time_point::maximum()), 416);
            return;
         }
         payload_len = range_end - range_start + 1;
      }

      // Raw file downloads obey the same max-bytes-in-flight admission control as JSON responses;
      // reject with the standard 503 busy response before any response state is built. The file
      // handle opened above to learn the size is dropped on return.
      if (auto error_str = verify_max_bytes_in_flight(payload_len); !error_str.empty()) {
         send_busy_response(std::move(error_str));
         return;
      }

      file_res_.emplace();
      file_res_->body() = std::move(body);

      if (byte_range) {
         file_res_->result(http::status::partial_content);
         // Bound the body to the requested range; the writer seeks to range_start and
         // stops after payload_len bytes so the response cannot over-send to EOF.
         file_res_->body().set_range(range_start, payload_len);
         file_res_->set(http::field::content_range,
            "bytes " + std::to_string(range_start) + "-" + std::to_string(range_end) + "/" + std::to_string(file_size));
         file_res_->content_length(payload_len);
      } else {
         file_res_->result(code);
         file_res_->content_length(file_size);
      }

      file_res_->version(11);
      file_res_->set(http::field::content_type, content_type);
      file_res_->set(http::field::accept_ranges, "bytes");
      file_res_->set(http::field::content_disposition, "attachment; filename=\"" + file_path.filename().string() + "\"");
      if (plugin_state_->server_header.size())
         file_res_->set(http::field::server, plugin_state_->server_header);
      file_res_->keep_alive(false); // close after file transfer

      write_begin_ = steady_clock::now();
      auto dt = write_begin_ - handle_begin_;
      handle_time_us_ += std::chrono::duration_cast<std::chrono::microseconds>(dt).count();

      write_response(*file_res_, payload_len, [this](beast::error_code ec, std::size_t bytes_transferred) {
         file_res_.reset();
         on_write(ec, bytes_transferred, true); // always close after file
      });
   }

   virtual void send_response(std::string&& json, unsigned int code) final {
      auto payload_size = json.size();
      write_begin_ = steady_clock::now();
      auto dt = write_begin_ - handle_begin_;
      handle_time_us_ += std::chrono::duration_cast<std::chrono::microseconds>(dt).count();

      res_->result(code);
      res_->body() = std::move(json);
      res_->prepare_payload();

      // Determine if we should close the connection after
      bool close = !(plugin_state_->keep_alive) || res_->need_eof();

      fc_dlog( plugin_state_->get_logger(), "Response: {} {}",
               remote_endpoint_, to_log_string(*res_) );

      // Counted only now: an invalid status or a body the status forbids throws above, and the write releases it.
      write_response(*res_, payload_size, [this, close](beast::error_code ec, std::size_t transferred) {
         on_write(ec, transferred, close);
      });
   }

   void run_session() {
      if(auto error_str = verify_max_requests_in_flight(); !error_str.empty()) {
         res_->keep_alive(false);
         send_busy_response(std::move(error_str));
         return;
      }

      do_read_header();
   }

   void do_eof() {
      is_send_exception_response_ = false;
      try {
         // Send a shutdown signal
         beast::error_code ec;
         socket_.shutdown(Socket::shutdown_both, ec);
         socket_.close(ec);
         // At this point the connection is closed gracefully
      } catch(...) {
         handle_exception();
      }
   }


   bool allow_host(const http::request<http::string_body>& req) {
      if constexpr(std::is_same_v<Socket, tcp::socket>) {
         const std::string host_str(req["host"]);
         if (host_str != local_address_)
            return sysio::allow_host(host_str, socket_, *plugin_state_);
      }
      return true;
   }

}; // end class beast_http_session

}// namespace sysio
