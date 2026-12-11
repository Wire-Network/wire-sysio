#include <cstdlib>
#include <filesystem>
#include <string_view>

#ifdef __APPLE__
#include <unistd.h>
#endif

/// Build-directory parent for a database in a map mode other than `mapped`: those modes refuse tmpfs, which the
/// system temp directory may be.
inline constexpr std::string_view disk_temp_root{CHAINBASE_TEST_DISK_TEMP_ROOT};

class temp_directory {
   std::filesystem::path tmp_path;

 public:
   temp_directory(const std::filesystem::path& tempFolder = std::filesystem::temp_directory_path()) {
      std::filesystem::path template_path{ tempFolder / "chainbase-tests-XXXXXX" };
      std::string tmp_buf = template_path.string();
      // The following is valid because the return array of std::string::data() is null-terminated since C++11
      if (mkdtemp(tmp_buf.data()) == nullptr)
         throw std::system_error(errno, std::generic_category(), __PRETTY_FUNCTION__);
      tmp_path = tmp_buf;
   }
   temp_directory(const temp_directory&) = delete;
   temp_directory(temp_directory&& other) { tmp_path.swap(other.tmp_path); }

   ~temp_directory() {
      if (!tmp_path.empty()) {
         std::error_code ec;
         std::filesystem::remove_all(tmp_path, ec);
      }
   }

   temp_directory& operator=(const temp_directory&) = delete;
   temp_directory& operator=(temp_directory&& other) {
      tmp_path.swap(other.tmp_path);
      return *this;
   }
   const std::filesystem::path& path() const { return tmp_path; }
};
