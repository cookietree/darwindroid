; SPDX-License-Identifier: BSD-2-Clause-Patent
; The GPU phase 1a probe's shaders (avf/gpu/remote/guest/avf-gpu-probe.c), written directly as AIR (Metal's LLVM IR dialect): there
; is no Metal compiler on the build hosts, and this is our own source, not compiled from or copied out of anyone's metallib.
; build-guest.sh assembles it with llvm-as into bare AIR bitcode, which the probe embeds and sends with nmb_library_new(air = true).
; Phase 1b's avf-metal-probe (metal/build-metal.sh) gets the same functions in a metallib for newLibraryWithData:, each in its own
; module (metal/split-ll.py, then metal/metallib.py).
; In Metal Shading Language the two functions are:
;
;   vertex float4 dd_probe_vertex(constant float2 *positions [[buffer(0)]], uint vid [[vertex_id]]) {
;       return float4(positions[vid], 0.0, 1.0);                        // the result is [[position]]
;   }
;   fragment float4 dd_probe_fragment(constant float4 &color [[buffer(0)]]) {
;       return color;                                                   // [[color(0)]]
;   }
;
; and a compute kernel for the probe's buffer check:
;
;   kernel void dd_probe_fill(device uint *out [[buffer(0)]], constant uint &seed [[buffer(1)]],
;                              uint id [[thread_position_in_grid]]) {
;       out[id] = id * 2654435761u + seed;
;   }
;
; Task 17 (avf-metal-probe -t S): coverage in a float attachment as QuartzCore's path and mask draws keep it, added up by blending and
; read back by framebuffer fetch (hence air.compile.framebuffer_fetch_enable, which the other functions do not use):
;
;   struct Coverage { float value [[color(1)]]; };
;   fragment Coverage dd_probe_coverage(constant float4 &value [[buffer(0)]]) {
;       return {value.x};                                               // blended into attachment 1 (One, One)
;   }
;   struct Covered { float4 color [[color(0)]]; float coverage [[color(1)]]; };
;   fragment Covered dd_probe_cover(float coverage [[color(1)]], constant float4 &color [[buffer(0)]]) {
;       return {color * min(fabs(coverage), 1.0f), 0.0f};               // attachment 1 back to 0 for the next shape
;   }
source_filename = "dd-probe.metal"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-macosx14.0.0"

define <{ <4 x float> }> @dd_probe_vertex(ptr addrspace(2) %positions, i32 zeroext %vid) {
  %index = zext i32 %vid to i64
  %slot = getelementptr <2 x float>, ptr addrspace(2) %positions, i64 %index
  %xy = load <2 x float>, ptr addrspace(2) %slot, align 8
  %position = shufflevector <2 x float> %xy, <2 x float> <float 0.000000e+00, float 1.000000e+00>, <4 x i32> <i32 0, i32 1, i32 2, i32 3>
  %out = insertvalue <{ <4 x float> }> undef, <4 x float> %position, 0
  ret <{ <4 x float> }> %out
}

define <4 x float> @dd_probe_fragment(ptr addrspace(2) %color) {
  %value = load <4 x float>, ptr addrspace(2) %color, align 16
  ret <4 x float> %value
}

define void @dd_probe_fill(ptr addrspace(1) %out, ptr addrspace(2) %seed, i32 zeroext %id) {
  %s = load i32, ptr addrspace(2) %seed, align 4
  %mixed = mul i32 %id, -1640531535
  %value = add i32 %mixed, %s
  %index = zext i32 %id to i64
  %slot = getelementptr i32, ptr addrspace(1) %out, i64 %index
  store i32 %value, ptr addrspace(1) %slot, align 4
  ret void
}

define float @dd_probe_coverage(ptr addrspace(2) %value) {
  %v = load <4 x float>, ptr addrspace(2) %value, align 16
  %x = extractelement <4 x float> %v, i64 0
  ret float %x
}

define <{ <4 x float>, float }> @dd_probe_cover(float %coverage, ptr addrspace(2) %color) {
  %c = load <4 x float>, ptr addrspace(2) %color, align 16
  %negative = fcmp olt float %coverage, 0.000000e+00
  %flipped = fneg float %coverage
  %magnitude = select i1 %negative, float %flipped, float %coverage
  %over = fcmp ogt float %magnitude, 1.000000e+00
  %amount = select i1 %over, float 1.000000e+00, float %magnitude
  %one = insertelement <4 x float> undef, float %amount, i64 0
  %all = shufflevector <4 x float> %one, <4 x float> undef, <4 x i32> zeroinitializer
  %scaled = fmul <4 x float> %c, %all
  %first = insertvalue <{ <4 x float>, float }> undef, <4 x float> %scaled, 0
  %out = insertvalue <{ <4 x float>, float }> %first, float 0.000000e+00, 1
  ret <{ <4 x float>, float }> %out
}

!air.vertex = !{!0}
!air.fragment = !{!5, !30, !35}
!air.kernel = !{!10}
!air.version = !{!16}
!air.language_version = !{!17}
!air.compile_options = !{!45}

!0 = !{ptr @dd_probe_vertex, !1, !3}
!1 = !{!2}
!2 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!3 = !{!4, !20}
!4 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"float2", !"air.arg_name", !"positions"}
!20 = !{i32 1, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}

!5 = !{ptr @dd_probe_fragment, !6, !8}
!6 = !{!7}
!7 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!8 = !{!9}
!9 = !{i32 0, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}

!10 = !{ptr @dd_probe_fill, !11, !12}
!11 = !{}
!12 = !{!13, !14, !15}
!13 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!14 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 4, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"seed"}
!15 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"id"}

!16 = !{i32 2, i32 6, i32 0}
!17 = !{!"Metal", i32 3, i32 1, i32 0}

!30 = !{ptr @dd_probe_coverage, !31, !33}
!31 = !{!32}
!32 = !{!"air.render_target", i32 1, i32 0, !"air.arg_type_name", !"float", !"air.arg_name", !"value"}
!33 = !{!34}
!34 = !{i32 0, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"value"}

!35 = !{ptr @dd_probe_cover, !36, !39}
!36 = !{!37, !38}
!37 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!38 = !{!"air.render_target", i32 1, i32 0, !"air.arg_type_name", !"float", !"air.arg_name", !"coverage"}
!39 = !{!40, !41}
!40 = !{i32 0, !"air.render_target", i32 1, !"air.arg_type_name", !"float", !"air.arg_name", !"coverage"}
!41 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}

!45 = !{!"air.compile.framebuffer_fetch_enable"}
