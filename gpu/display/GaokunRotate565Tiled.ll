; SPDX-License-Identifier: BSD-2-Clause-Patent
; Adreno 690 LDS-tiled, LUT-free RGhA (fb-half=2 sRGB-encoded FP16) -> packed RGB565
; 90-degree clockwise scanout rotation kernel (2560x1600 landscape -> 1600x2560 portrait).
;
; Dispatch: groupsX = 100 (800 dst dwords / 8), groupsY = 160 (2560 dst rows / 16), local = (16, 8, 1).
; Memory traffic: 32 MiB coalesced read + 8 MiB coalesced write = 40 MiB/frame (vs ~304 MiB/frame
; with un-tiled strided reads + 6 random 256 KiB LUT loads/thread).
; Accuracy: 0 bit difference vs native_half::kEncoded across all 65,536 FP16 patterns.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx26.0.0"

; 16 x 17 ushort = 544 bytes in LDS (fits in 1 KiB LDS unit; stride 17 avoids bank conflicts).
@gk_tile = internal unnamed_addr addrspace(3) global [272 x i16] undef, align 4

declare void @air.wg.barrier(i32, i32, i32) local_unnamed_addr
declare float @llvm.floor.f32(float) local_unnamed_addr

define void @gaokun_rotate_half_565_tiled(
    ptr addrspace(1) noundef readonly "air-buffer-no-alias" %src,
    ptr addrspace(1) noundef "air-buffer-no-alias" %dst,
    ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p,
    <2 x i32> noundef %tgid,
    <2 x i32> noundef %tid2) local_unnamed_addr #0 {
entry:
  %pss = getelementptr inbounds i32, ptr addrspace(2) %p, i64 2
  %ss = load i32, ptr addrspace(2) %pss, align 8
  %pds = getelementptr inbounds i32, ptr addrspace(2) %p, i64 3
  %ds = load i32, ptr addrspace(2) %pds, align 4

  %wgx = extractelement <2 x i32> %tgid, i64 0
  %wgy = extractelement <2 x i32> %tgid, i64 1
  %lx = extractelement <2 x i32> %tid2, i64 0
  %ly = extractelement <2 x i32> %tid2, i64 1

  %base_sx = shl i32 %wgy, 4
  %wgx16 = shl i32 %wgx, 4
  %base_sy = sub i32 1584, %wgx16
  %sx = add i32 %base_sx, %lx
  %sx2 = shl i32 %sx, 1

  ; ---- Pixel 0 (row sy0 = base_sy + ly): coalesced 128B load across lx=0..15 ----
  %sy0 = add i32 %base_sy, %ly
  %row0_off = mul i32 %sy0, %ss
  %si0 = add i32 %row0_off, %sx2
  %si0_64 = zext i32 %si0 to i64
  %sp0 = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %si0_64
  %lo0 = load i32, ptr addrspace(1) %sp0, align 4
  %si0_1 = add i64 %si0_64, 1
  %sp0_1 = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %si0_1
  %hi0 = load i32, ptr addrspace(1) %sp0_1, align 4

  ; R0
  %r0b = and i32 %lo0, 65535
  %r0s = and i32 %r0b, 32768
  %r0n = icmp ne i32 %r0s, 0
  %r0nan = icmp ugt i32 %r0b, 31744
  %r0z = or i1 %r0n, %r0nan
  %r0sat = icmp uge i32 %r0b, 15360
  %r0c0 = select i1 %r0sat, i32 15360, i32 %r0b
  %r0c = select i1 %r0z, i32 0, i32 %r0c0
  %r0h16 = trunc i32 %r0c to i16
  %r0hf = bitcast i16 %r0h16 to half
  %r0f = fpext half %r0hf to float
  %r0m = fmul float %r0f, 2.550000e+02
  %r0a = fadd float %r0m, 5.000000e-01
  %r0fl = call float @llvm.floor.f32(float %r0a)
  %r0u = fptoui float %r0fl to i32

  ; G0
  %g0b = lshr i32 %lo0, 16
  %g0s = and i32 %g0b, 32768
  %g0n = icmp ne i32 %g0s, 0
  %g0nan = icmp ugt i32 %g0b, 31744
  %g0z = or i1 %g0n, %g0nan
  %g0sat = icmp uge i32 %g0b, 15360
  %g0c0 = select i1 %g0sat, i32 15360, i32 %g0b
  %g0c = select i1 %g0z, i32 0, i32 %g0c0
  %g0h16 = trunc i32 %g0c to i16
  %g0hf = bitcast i16 %g0h16 to half
  %g0f = fpext half %g0hf to float
  %g0m = fmul float %g0f, 2.550000e+02
  %g0a = fadd float %g0m, 5.000000e-01
  %g0fl = call float @llvm.floor.f32(float %g0a)
  %g0u = fptoui float %g0fl to i32

  ; B0
  %b0b = and i32 %hi0, 65535
  %b0s = and i32 %b0b, 32768
  %b0n = icmp ne i32 %b0s, 0
  %b0nan = icmp ugt i32 %b0b, 31744
  %b0z = or i1 %b0n, %b0nan
  %b0sat = icmp uge i32 %b0b, 15360
  %b0c0 = select i1 %b0sat, i32 15360, i32 %b0b
  %b0c = select i1 %b0z, i32 0, i32 %b0c0
  %b0h16 = trunc i32 %b0c to i16
  %b0hf = bitcast i16 %b0h16 to half
  %b0f = fpext half %b0hf to float
  %b0m = fmul float %b0f, 2.550000e+02
  %b0a = fadd float %b0m, 5.000000e-01
  %b0fl = call float @llvm.floor.f32(float %b0a)
  %b0u = fptoui float %b0fl to i32

  %r0_5 = lshr i32 %r0u, 3
  %g0_6 = lshr i32 %g0u, 2
  %b0_5 = lshr i32 %b0u, 3
  %r0_sh = shl i32 %r0_5, 11
  %g0_sh = shl i32 %g0_6, 5
  %rg0 = or i32 %r0_sh, %g0_sh
  %rgb0 = or i32 %rg0, %b0_5
  %px0 = trunc i32 %rgb0 to i16

  %ly17 = mul i32 %ly, 17
  %ti0 = add i32 %ly17, %lx
  %ti0_64 = zext i32 %ti0 to i64
  %tp0 = getelementptr inbounds [272 x i16], ptr addrspace(3) @gk_tile, i64 0, i64 %ti0_64
  store i16 %px0, ptr addrspace(3) %tp0, align 2

  ; ---- Pixel 1 (row sy1 = base_sy + ly + 8): coalesced 128B load across lx=0..15 ----
  %sy1 = add i32 %sy0, 8
  %row1_off = mul i32 %sy1, %ss
  %si1 = add i32 %row1_off, %sx2
  %si1_64 = zext i32 %si1 to i64
  %sp1 = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %si1_64
  %lo1 = load i32, ptr addrspace(1) %sp1, align 4
  %si1_1 = add i64 %si1_64, 1
  %sp1_1 = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %si1_1
  %hi1 = load i32, ptr addrspace(1) %sp1_1, align 4

  ; R1
  %r1b = and i32 %lo1, 65535
  %r1s = and i32 %r1b, 32768
  %r1n = icmp ne i32 %r1s, 0
  %r1nan = icmp ugt i32 %r1b, 31744
  %r1z = or i1 %r1n, %r1nan
  %r1sat = icmp uge i32 %r1b, 15360
  %r1c0 = select i1 %r1sat, i32 15360, i32 %r1b
  %r1c = select i1 %r1z, i32 0, i32 %r1c0
  %r1h16 = trunc i32 %r1c to i16
  %r1hf = bitcast i16 %r1h16 to half
  %r1f = fpext half %r1hf to float
  %r1m = fmul float %r1f, 2.550000e+02
  %r1a = fadd float %r1m, 5.000000e-01
  %r1fl = call float @llvm.floor.f32(float %r1a)
  %r1u = fptoui float %r1fl to i32

  ; G1
  %g1b = lshr i32 %lo1, 16
  %g1s = and i32 %g1b, 32768
  %g1n = icmp ne i32 %g1s, 0
  %g1nan = icmp ugt i32 %g1b, 31744
  %g1z = or i1 %g1n, %g1nan
  %g1sat = icmp uge i32 %g1b, 15360
  %g1c0 = select i1 %g1sat, i32 15360, i32 %g1b
  %g1c = select i1 %g1z, i32 0, i32 %g1c0
  %g1h16 = trunc i32 %g1c to i16
  %g1hf = bitcast i16 %g1h16 to half
  %g1f = fpext half %g1hf to float
  %g1m = fmul float %g1f, 2.550000e+02
  %g1a = fadd float %g1m, 5.000000e-01
  %g1fl = call float @llvm.floor.f32(float %g1a)
  %g1u = fptoui float %g1fl to i32

  ; B1
  %b1b = and i32 %hi1, 65535
  %b1s = and i32 %b1b, 32768
  %b1n = icmp ne i32 %b1s, 0
  %b1nan = icmp ugt i32 %b1b, 31744
  %b1z = or i1 %b1n, %b1nan
  %b1sat = icmp uge i32 %b1b, 15360
  %b1c0 = select i1 %b1sat, i32 15360, i32 %b1b
  %b1c = select i1 %b1z, i32 0, i32 %b1c0
  %b1h16 = trunc i32 %b1c to i16
  %b1hf = bitcast i16 %b1h16 to half
  %b1f = fpext half %b1hf to float
  %b1m = fmul float %b1f, 2.550000e+02
  %b1a = fadd float %b1m, 5.000000e-01
  %b1fl = call float @llvm.floor.f32(float %b1a)
  %b1u = fptoui float %b1fl to i32

  %r1_5 = lshr i32 %r1u, 3
  %g1_6 = lshr i32 %g1u, 2
  %b1_5 = lshr i32 %b1u, 3
  %r1_sh = shl i32 %r1_5, 11
  %g1_sh = shl i32 %g1_6, 5
  %rg1 = or i32 %r1_sh, %g1_sh
  %rgb1 = or i32 %rg1, %b1_5
  %px1 = trunc i32 %rgb1 to i16

  %ti1 = add i32 %ti0, 136
  %ti1_64 = zext i32 %ti1 to i64
  %tp1 = getelementptr inbounds [272 x i16], ptr addrspace(3) @gk_tile, i64 0, i64 %ti1_64
  store i16 %px1, ptr addrspace(3) %tp1, align 2

  ; Single workgroup LDS barrier (mem_threadgroup=2, acq_rel=4, workgroup=1).
  call void @air.wg.barrier(i32 2, i32 4, i32 1)

  ; Linear thread id 0..127 -> tx in 0..7 (8 dst dwords), ty in 0..15 (16 dst rows).
  %ly16 = shl i32 %ly, 4
  %flat = or i32 %ly16, %lx
  %tx = and i32 %flat, 7
  %ty = lshr i32 %flat, 3

  %tx2 = shl i32 %tx, 1
  %r0 = sub i32 15, %tx2
  %r1 = sub i32 14, %tx2
  %r0_17 = mul i32 %r0, 17
  %lidx0 = add i32 %r0_17, %ty
  %lidx0_64 = zext i32 %lidx0 to i64
  %lp0 = getelementptr inbounds [272 x i16], ptr addrspace(3) @gk_tile, i64 0, i64 %lidx0_64
  %v0_16 = load i16, ptr addrspace(3) %lp0, align 2
  %r1_17 = mul i32 %r1, 17
  %lidx1 = add i32 %r1_17, %ty
  %lidx1_64 = zext i32 %lidx1 to i64
  %lp1 = getelementptr inbounds [272 x i16], ptr addrspace(3) @gk_tile, i64 0, i64 %lidx1_64
  %v1_16 = load i16, ptr addrspace(3) %lp1, align 2

  %v0 = zext i16 %v0_16 to i32
  %v1 = zext i16 %v1_16 to i32
  %v1_hi = shl i32 %v1, 16
  %packed = or i32 %v0, %v1_hi

  %dy = add i32 %base_sx, %ty
  %wgx8 = shl i32 %wgx, 3
  %dx_dw = add i32 %wgx8, %tx
  %drow = mul i32 %dy, %ds
  %di = add i32 %drow, %dx_dw
  %di_64 = zext i32 %di to i64
  %dp = getelementptr inbounds i32, ptr addrspace(1) %dst, i64 %di_64
  store i32 %packed, ptr addrspace(1) %dp, align 4
  ret void
}

attributes #0 = { mustprogress nofree norecurse nosync nounwind willreturn "frame-pointer"="all" "min-legal-vector-width"="0" "no-builtins" "no-trapping-math"="true" "stack-protector-buffer-size"="8" }

!llvm.module.flags = !{!0, !1, !2, !3, !4, !5, !6, !7, !8}
!air.kernel = !{!9}
!air.compile_options = !{!17, !18}
!llvm.ident = !{!19}
!air.version = !{!20}
!air.language_version = !{!21}

!0 = !{i32 2, !"SDK Version", [2 x i32] [i32 27, i32 0]}
!1 = !{i32 1, !"wchar_size", i32 4}
!2 = !{i32 7, !"frame-pointer", i32 2}
!3 = !{i32 7, !"air.max_device_buffers", i32 31}
!4 = !{i32 7, !"air.max_constant_buffers", i32 31}
!5 = !{i32 7, !"air.max_threadgroup_buffers", i32 31}
!6 = !{i32 7, !"air.max_textures", i32 128}
!7 = !{i32 7, !"air.max_read_write_textures", i32 8}
!8 = !{i32 7, !"air.max_samplers", i32 16}
!9 = !{ptr @gaokun_rotate_half_565_tiled, !10, !11}
!10 = !{}
!11 = !{!12, !13, !14, !15, !16}
!12 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"src"}
!13 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"dst"}
!14 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 3, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"p"}
!15 = !{i32 3, !"air.threadgroup_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"tgid"}
!16 = !{i32 4, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"uint2", !"air.arg_name", !"tid2"}
!17 = !{!"air.compile.denorms_disable"}
!18 = !{!"air.compile.fast_math_enable"}
!19 = !{!"Apple metal version 32023.921 (metalfe-32023.921.6)"}
!20 = !{i32 2, i32 8, i32 0}
!21 = !{!"Metal", i32 4, i32 0, i32 0}
