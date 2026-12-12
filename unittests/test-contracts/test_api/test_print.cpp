#include <sysio/sysio.hpp>
#include <sysio/print.hpp>

#include "test_api.hpp"

#include <array>
#include <span>
#include <string_view>

// Every case prints through the print_fmt intrinsic; the CDT packs each argument with its type, and the host formats.

void test_print::test_prints_l() {
  char ab[] = { 'a', 'b' };
  const char test[] = "test";
  sysio::print(std::string_view(ab, 2));
  sysio::print(std::string_view(ab, 1));
  sysio::print(std::string_view(ab, 0));
  sysio::print(std::string_view(test, sizeof(test)-1));
}

void test_print::test_prints() {
   sysio::print("ab");
   // A char array prints up to its first NUL.
   sysio::print("c\0test_prints");
   sysio::print("efg");
}

void test_print::test_printi() {
   sysio::print(int64_t{0});
   sysio::print(int64_t{556644});
   sysio::print(int64_t{-1});
}

void test_print::test_printui() {
   sysio::print(uint64_t{0});
   sysio::print(uint64_t{556644});
   sysio::print((uint64_t)-1);
}

void test_print::test_printi128() {
  int128_t a(1);
  int128_t b(0);
  int128_t c(std::numeric_limits<int128_t>::lowest());
  int128_t d(-87654323456);
  sysio::print_fmt("{}\n{}\n{}\n{}\n", a, b, c, d);
}

void test_print::test_printui128() {
  uint128_t a((uint128_t)-1);
  uint128_t b(0);
  uint128_t c(87654323456);
  sysio::print_fmt("{}\n{}\n{}\n", a, b, c);
}

void test_print::test_printn() {
   sysio::print(sysio::name{"1"});
   sysio::print(sysio::name{"5"});
   sysio::print(sysio::name{"a"});
   sysio::print(sysio::name{"z"});

   sysio::print(sysio::name{"abc"});
   sysio::print(sysio::name{"123"});

   sysio::print(sysio::name{"abc.123"});
   sysio::print(sysio::name{"123.abc"});

   sysio::print(sysio::name{"12345abcdefgj"});
   sysio::print(sysio::name{"ijklmnopqrstj"});
   sysio::print(sysio::name{"vwxyz.12345aj"});

   sysio::print(sysio::name{"111111111111j"});
   sysio::print(sysio::name{"555555555555j"});
   sysio::print(sysio::name{"aaaaaaaaaaaaj"});
   sysio::print(sysio::name{"zzzzzzzzzzzzj"});
}


void test_print::test_printsf() {
   float x = 1.0f / 2.0f;
   float y = 5.0f * -0.75f;
   float z = 2e-6f / 3.0f;
   sysio::print_fmt("{}\n{}\n{}\n", x, y, z);
}

void test_print::test_printdf() {
   double x = 1.0 / 2.0;
   double y = 5.0 * -0.75;
   double z = 2e-6 / 3.0;
   sysio::print_fmt("{}\n{}\n{}\n", x, y, z);
}

void test_print::test_printqf() {
   long double x = 1.0l / 2.0l;
   long double y = 5.0l * -0.75l;
   long double z = 2e-6l / 3.0l;
   sysio::print_fmt("{}\n{}\n{}\n", x, y, z);
}

void test_print::test_print_simple() {
    const std::string cvalue = "cvalue";
    sysio::print(cvalue);
    std::string value = "value";
    sysio::print(std::move(value));
}

void test_print::test_print_fmt() {
   const std::array<uint8_t, 3> bytes{ 0x01, 0xab, 0xff };
   sysio::print_fmt("[{:>6}] [{:#x}] [{:.2f}] [{:<5}] [{}] [{}]",
                    int64_t{-42}, uint64_t{255}, 3.14159, sysio::name{"bob"}, true,
                    std::span<const uint8_t>(bytes));
}
