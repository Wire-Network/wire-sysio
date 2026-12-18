#include "base_actions.hpp"
#include <boost/exception/diagnostic_information.hpp>
#include <boost/exception_ptr.hpp>
#include <fc/exception/exception.hpp>

#include <stdexcept>

std::ofstream open_output_file(const std::filesystem::path& path) {
   std::ofstream out(path);
   if (!out)
      throw std::runtime_error("Unable to open '" + path.generic_string() + "' for writing");
   return out;
}

void close_output_file(std::ofstream& out, const std::filesystem::path& path) {
   out.close();
   if (out.fail())
      throw std::runtime_error("Unable to write '" + path.generic_string() + "'");
}

void sys_util_exception_handler::print_exception() noexcept {
   try {
      throw;
   } catch(const fc::exception& e) {
      elog("{}", e.to_detail_string());
   } catch(const boost::exception& e) {
      elog("{}", boost::diagnostic_information(e));
   } catch(const CLI::RuntimeError& e) {
      // avoid reporting it twice, RuntimeError is only for cli11
   } catch(const std::exception& e) {
      elog("{}", e.what());
   } catch(...) {
      elog("unknown exception");
   }
}
