#pragma once

#include <fc/log/logger.hpp>

#include <spdlog/logger.h>
#include <spdlog/sinks/ostream_sink.h>

#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

namespace fc::test {

/// Captures what the default logger writes at info level and above, and restores the logger on every exit path.
/// The logger is swapped without synchronization, so create and destroy a capture only while no other thread logs,
/// and read `text()` only once no other thread can still log.
class log_capture {
 public:
   /// Logger name of the sink a capture installs.
   static constexpr std::string_view logger_name = "fc-test-log-capture";
   /// spdlog pattern that keeps only the message text.
   static constexpr std::string_view pattern = "%v";

   log_capture() {
      auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(_output);
      sink->set_pattern(std::string(pattern));
      _saved_agent = std::make_unique<spdlog::logger>(std::string(logger_name), std::move(sink));

      auto& logger   = fc::logger::default_logger();
      _saved_level   = logger.get_log_level();
      _saved_enabled = logger.is_enabled();
      // Installs the capturing agent and keeps the previous one in a single step.
      std::swap(_saved_agent, logger.get_agent_logger());
      logger.set_log_level(fc::log_level::info);
      logger.set_enabled(true);
   }

   ~log_capture() {
      auto& logger = fc::logger::default_logger();
      std::swap(_saved_agent, logger.get_agent_logger());
      logger.set_log_level(_saved_level);
      logger.set_enabled(_saved_enabled);
   }

   log_capture(const log_capture&)            = delete;
   log_capture& operator=(const log_capture&) = delete;

   /// Everything logged since the capture began.
   std::string text() const { return _output.str(); }

 private:
   std::ostringstream              _output;
   fc::log_level                   _saved_level   = fc::log_level::info;
   bool                            _saved_enabled = true;
   std::unique_ptr<spdlog::logger> _saved_agent;
};

} // namespace fc::test
