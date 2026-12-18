;; Rejects every action and notification, except the two system actions that let it be installed: `newaccount`
;; creating `rejectall`, and `setcode` on sysio while `rejectall` does not exist yet.
;; Rebuild reject_all.wasm with: cdt-wast2wasm reject_all.wast -o reject_all.wasm
(module
 (import "env" "sysio_assert_message" (func $abort_with (param i32 i32)))
 (import "env" "is_account" (func $is_account (param i64) (result i32)))
 (import "env" "read_action_data" (func $read_action_data (param i32 i32) (result i32)))
 (import "env" "action_data_size" (func $action_data_size (result i32)))
 (memory 1)
 (export "apply" (func $apply))
 (func $apply (param $receiver i64) (param $code i64) (param $action i64) (local $size i32)
  ;; Names: sysio -4057485978539917312, newaccount -7297973096368160768, setcode -4417316391904870400,
  ;; rejectall -4999377783415635968.
  (if (i64.ne (local.get $receiver) (local.get $code))
   (then (call $abort_with (i32.const 64) (i32.const 27))))
  (if (i64.eq (local.get $code) (i64.const -4057485978539917312))
   (then
    (local.set $size (call $action_data_size))
    (if (i32.gt_u (local.get $size) (i32.const 16)) (then (local.set $size (i32.const 16))))
    (drop (call $read_action_data (i32.const 0) (local.get $size)))
    ;; newaccount(creator, name, ...)
    (if (i32.and (i64.eq (local.get $action) (i64.const -7297973096368160768))
                 (i32.ge_u (local.get $size) (i32.const 16)))
     (then (if (i64.eq (i64.load (i32.const 8)) (i64.const -4999377783415635968)) (then (return)))))
    ;; setcode(account, ...)
    (if (i32.and (i64.eq (local.get $action) (i64.const -4417316391904870400))
                 (i32.ge_u (local.get $size) (i32.const 8)))
     (then (if (i64.eq (i64.load (i32.const 0)) (i64.const -4057485978539917312))
      (then (if (i32.eqz (call $is_account (i64.const -4999377783415635968))) (then (return)))))))))
  (call $abort_with (i32.const 32) (i32.const 21)))
 (data (i32.const 32) "rejecting all actions")
 (data (i32.const 64) "rejecting all notifications")
)
