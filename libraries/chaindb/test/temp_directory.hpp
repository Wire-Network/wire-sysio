#include <cstdlib>
#include <filesystem>

#ifdef __APPLE__
#include <unistd.h>
#endif

/// Environment variable naming the directory `disk_temp_root()` returns, for a build directory that is on tmpfs.
inline constexpr const char* disk_temp_root_env = "CHAINBASE_TEST_DISK_DIR";

/// Parent for a database in a map mode other than `mapped`: those modes refuse tmpfs, which the system temp directory
/// may be. The build directory unless `disk_temp_root_env` is set.
inline std::filesystem::path disk_temp_root() {
   if (const char* dir = std::getenv(disk_temp_root_env); dir && *dir)
      return dir;
   return CHAINBASE_TEST_DISK_TEMP_ROOT;
}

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
