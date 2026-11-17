;; Test that --no-placeholders splits mixed-owner active funcref element
;; segments on non-dispatch tables into contiguous single-owner sub-segments so
;; secondary functions move to their secondary modules without primary
;; trampolines.

;; RUN: wasm-split -all -g %s --no-placeholders --split-funcs=sec1,sec2 -o1 %t.1.wasm -o2 %t.2.wasm
;; RUN: wasm-dis -all %t.1.wasm | filecheck %s --check-prefix=PRIMARY
;; RUN: wasm-dis -all %t.2.wasm | filecheck %s --check-prefix=SECONDARY

;; PRIMARY:      (table $vtable 4 funcref)
;; PRIMARY:      (elem $0 (i32.const 0) $prim)
;; PRIMARY-NOT:  trampoline
;; PRIMARY-NOT:  $sec1

;; SECONDARY:    (import "primary" "vtable" (table $vtable 4 funcref))
;; SECONDARY:    (elem $0 (i32.const 2) $sec1 $sec2)

(module
  (type $fn (func (result i32)))
  (table $dispatch 2 funcref)
  (table $vtable (export "vtable") 4 funcref)
  (elem (table $vtable) (i32.const 0) funcref
    (ref.func $prim)
    (ref.null func)
    (ref.func $sec1)
    (ref.func $sec2)
  )

  (func $prim (export "prim") (param $i i32) (result i32)
    (call_indirect $vtable (type $fn) (local.get $i))
  )
  (func $sec1 (param $i i32) (result i32)
    (i32.const 10)
  )
  (func $sec2 (param $i i32) (result i32)
    (i32.const 20)
  )
)
