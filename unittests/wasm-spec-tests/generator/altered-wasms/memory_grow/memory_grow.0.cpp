#include <sysio/sysio.hpp>

extern "C" {
   int32_t _size() {
      return 0;
   }

   void _store_at_zero() {
      return;
   }

   int32_t _load_at_zero() {
      return 0;
   }

   void _store_at_page_size() {
      return;
   }

   int32_t _load_at_page_size() {
      return 0;
   }

   int32_t _grow(int32_t) {
      return 0;
   }

   void sub_apply_0() {
      _store_at_zero();

   }
   void sub_apply_1() {
      _load_at_zero();

   }
   void sub_apply_2() {
      _store_at_page_size();

   }
   void sub_apply_3() {
      _load_at_page_size();

   }
   void sub_apply_4() {
      _store_at_page_size();

   }
   void sub_apply_5() {
      _load_at_page_size();

   }
   void sub_apply_6() {
      int32_t x1 = _size();
      sysio::check(x1 == (int32_t)1, "_size fail 1", 12);

      int32_t x2 = _grow((int32_t)1);
      sysio::check(x2 == (int32_t)1, "_grow fail 2", 12);

      int32_t x3 = _size();
      sysio::check(x3 == (int32_t)2, "_size fail 3", 12);

      int32_t x4 = _load_at_zero();
      sysio::check(x4 == (int32_t)0, "_load_at_zero fail 4", 20);

      _store_at_zero();

      int32_t x6 = _load_at_zero();
      sysio::check(x6 == (int32_t)2, "_load_at_zero fail 6", 20);

      int32_t x7 = _grow((int32_t)4);
      sysio::check(x7 == (int32_t)2, "_grow fail 7", 12);

      int32_t x8 = _size();
      sysio::check(x8 == (int32_t)6, "_size fail 8", 12);

      int32_t x9 = _load_at_zero();
      sysio::check(x9 == (int32_t)2, "_load_at_zero fail 9", 20);

      _store_at_zero();

      int32_t x11 = _load_at_zero();
      sysio::check(x11 == (int32_t)2, "_load_at_zero fail 11", 21);

      int32_t x12 = _load_at_page_size();
      sysio::check(x12 == (int32_t)0, "_load_at_page_size fail 12", 26);

      _store_at_page_size();

      int32_t x14 = _load_at_page_size();
      sysio::check(x14 == (int32_t)3, "_load_at_page_size fail 14", 26);

   }
   void apply(uint64_t, uint64_t, uint64_t test_to_run) {
      volatile uint64_t* r = (uint64_t*)0;
      *r = 0;
      switch(test_to_run) {
         case 0:
            sub_apply_0();
            break;
         case 1:
            sub_apply_1();
            break;
         case 2:
            sub_apply_2();
            break;
         case 3:
            sub_apply_3();
            break;
         case 4:
            sub_apply_4();
            break;
         case 5:
            sub_apply_5();
            break;
         case 6:
            sub_apply_6();
            break;
      }
   }
}
