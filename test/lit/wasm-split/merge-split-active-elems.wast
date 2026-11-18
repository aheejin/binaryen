;; Test end-to-end wasm-merge -> wasm-opt -> wasm-split preservation and
;; splitting of non-function (e.g. i31ref) active element segments, ensuring
;; guarded table reads are not speculatively hoisted into `select` under -tnh
;; or --ignore-implicit-traps when split-manifest is provided.

;; RUN: wasm-merge -all %s first %s.second second --output-manifest %t.manifest -o %t.merged.wasm
;; RUN: cat %t.manifest | filecheck %s --check-prefix=MANIFEST
;; RUN: wasm-opt -all %t.merged.wasm -Os --traps-never-happen --pass-arg=split-manifest@%t.manifest -g -o %t.opt.wasm
;; RUN: wasm-split -all %t.opt.wasm --multi-split --no-placeholders --import-namespace=NS --manifest=%t.manifest --out-prefix=%t. -g -o %t.primary.wasm
;; RUN: wasm-dis -all %t.primary.wasm | filecheck %s --check-prefix=PRIMARY
;; RUN: wasm-dis -all %t.second.wasm | filecheck %s --check-prefix=SECOND
;; RUN: wasm-opt -all %t.merged.wasm -Os --ignore-implicit-traps --pass-arg=split-manifest@%t.manifest -g -o %t.opt_iit.wasm
;; RUN: wasm-split -all %t.opt_iit.wasm --multi-split --no-placeholders --import-namespace=NS --manifest=%t.manifest --out-prefix=%t.iit. -g -o %t.primary_iit.wasm
;; RUN: wasm-dis -all %t.primary_iit.wasm | filecheck %s --check-prefix=PRIMARY

;; MANIFEST:      second
;; MANIFEST-NEXT: sec_fn
;; MANIFEST-NEXT: elem:0_1

;; PRIMARY:      (table $tags 4 i31ref)
;; PRIMARY:      (elem $0 (table $tags) (i32.const 0) i31ref (item (ref.i31
;; PRIMARY-NEXT:  (i32.const 11)
;; PRIMARY-NEXT: )))
;; PRIMARY-NOT:  (i32.const 22)
;; PRIMARY:      (export "tags" (table $tags))
;; PRIMARY:      (func $read_tag (type ${{.*}}) (param $0 i32) (param $1 i32) (result i32)
;; PRIMARY-NEXT:  (if (result i32)
;; PRIMARY-NEXT:   (local.get $0)
;; PRIMARY-NEXT:   (then
;; PRIMARY-NEXT:    (i31.get_u
;; PRIMARY-NEXT:     (table.get $tags
;; PRIMARY-NEXT:      (local.get $1)
;; PRIMARY-NEXT:     )
;; PRIMARY-NEXT:    )
;; PRIMARY-NEXT:   )
;; PRIMARY-NEXT:   (else
;; PRIMARY-NEXT:    (i32.const -1)
;; PRIMARY-NEXT:   )
;; PRIMARY-NEXT:  )
;; PRIMARY-NEXT: )

;; SECOND:      (import "NS" "tags" (table $tags 4 i31ref))
;; SECOND:      (elem $0_1 (table $tags) (i32.const 2) i31ref (item (ref.i31
;; SECOND-NEXT:  (i32.const 22)
;; SECOND-NEXT: )))
;; SECOND:      (func $sec_fn (type ${{.*}}) (result i32)

(module
  (table $tags (export "tags") 4 i31ref)
  (elem (table $tags) (i32.const 0) i31ref (item (ref.i31 (i32.const 11))))

  (func $read_tag (export "read_tag") (param $cond i32) (param $idx i32) (result i32)
    (if (result i32)
      (local.get $cond)
      (then
        (i31.get_u (table.get $tags (local.get $idx)))
      )
      (else
        (i32.const -1)
      )
    )
  )
)
