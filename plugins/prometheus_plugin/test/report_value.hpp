#pragma once

#include <boost/test/unit_test.hpp>

#include <sstream>
#include <string>

/// @return the value of @p series, a metric name with its labels as the text format prints them, in the prometheus text
///         report @p report; fails the test case when the report has no such series
inline double series_value(const std::string& report, const std::string& series) {
   std::istringstream lines(report);
   const std::string  prefix = series + ' ';
   for (std::string line; std::getline(lines, line);) {
      if (line.starts_with(prefix))
         return std::stod(line.substr(prefix.size()));
   }
   BOOST_REQUIRE_MESSAGE(false, "series " << series << " is not in the report");
   return 0;
}
