; Hand-written AIR fragment function for catest: returns half4(0, 1, 0, 1)
; to render target 0. Checks the FS -> render target path with a non-zero
; value (catest "green").
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.7.0"

define <4 x half> @const_green_frag() {
  ret <4 x half> <half 0xH0000, half 0xH3C00, half 0xH0000, half 0xH3C00>
}

!air.fragment = !{!0}
!0 = !{ptr @const_green_frag, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4", !"air.arg_name", !"color0"}
!3 = !{}
