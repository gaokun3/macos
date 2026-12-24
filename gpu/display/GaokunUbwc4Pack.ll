; SPDX-License-Identifier: BSD-2-Clause-Patent
; Adreno 690 Zero-Rotation, Zero-LDS, LUT-free UBWC 4.0 32-bit RGB (ABGR8888 / XBGR8888)
; macrotile + 0x1F flag-plane compute packers for SC8280XP DPU 8.0 Dual-VIG inline 90-deg scanout:
;   1. @gaokun_pack_ubwc4_bgra8 : 32-bit linear BGRA8 (0xAARRGGBB) -> canonical UBWC4 ABGR8888
;   2. @gaokun_pack_ubwc4_half  : 64-bit linear RGhA  (sRGB FP16)  -> canonical UBWC4 ABGR8888
;
; Dispatch (for 2560x1600):
;   local  = (16, 4, 1) = 64 threads = 1 single A690 Wave64 (1 UBWC 16x4 = 256 B block/workgroup)
;   groups = (160, 400, 1) = 64,000 blocks = 4,096,000 pixels
; Constant uint4 %p (location_index 3, 16 B):
;   p[0] = srcStrideDwords   (2560 for BGRA8 @ 10240 B, 5120 for RGhA @ 20480 B)
;   p[1] = pixelOffsetDwords (0x13000 / 4 = 19456)
;   p[2] = mtRowStrideDwords (macrotileStride * 1024 = 40960 for width=2560)
;   p[3] = bankMaskBlock (4 for HBB15, 0 for HBB16). Fixed 2560-wide
;          rows have 48 flag dwords. Precompute on CPU to avoid IR3 preamble.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx26.0.0"

declare float @llvm.floor.f32(float) local_unnamed_addr

define void @gaokun_pack_ubwc4_bgra8(
    ptr addrspace(1) noundef readonly "air-buffer-no-alias" %src,
    ptr addrspace(1) noundef "air-buffer-no-alias" %dst,
    ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p,
    <2 x i32> noundef %tgid,
    <2 x i32> noundef %tid2) local_unnamed_addr #0 {
entry:
  %ss = load i32, ptr addrspace(2) %p, align 16
  %p1 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 1
  %pix_off = load i32, ptr addrspace(2) %p1, align 4
  %p2 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 2
  %mt_stride = load i32, ptr addrspace(2) %p2, align 8
  %p3 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 3
  %bcfg = load i32, ptr addrspace(2) %p3, align 4

  %bx = extractelement <2 x i32> %tgid, i64 0
  %by = extractelement <2 x i32> %tgid, i64 1
  %lx = extractelement <2 x i32> %tid2, i64 0
  %ly = extractelement <2 x i32> %tid2, i64 1

  ; Coalesced 64-byte row load from linear BGRA8 source:
  %sx_base = shl i32 %bx, 4
  %sx = or i32 %sx_base, %lx
  %sy_base = shl i32 %by, 2
  %sy = or i32 %sy_base, %ly
  %row_off = mul i32 %sy, %ss
  %si = add i32 %row_off, %sx
  %si64 = zext i32 %si to i64
  %sp = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %si64
  %bgra = load i32, ptr addrspace(1) %sp, align 4

  ; Swap R <-> B: 0xAARRGGBB -> canonical UBWC 0xAABBGGRR
  %ga = and i32 %bgra, -16711936
  %r_hi = and i32 %bgra, 16711680
  %r_lo = lshr i32 %r_hi, 16
  %b_lo = and i32 %bgra, 255
  %b_hi = shl i32 %b_lo, 16
  %rb = or i32 %r_lo, %b_hi
  %abgr = or i32 %ga, %rb

  ; Exact Mesa fd6 8-channel macrotile + HBB bank-swizzled block dword offset:
  %bx0 = and i32 %bx, 1
  %bx0_7 = mul i32 %bx0, 7
  %bx12 = and i32 %bx, 6
  %bx_hi = lshr i32 %bx, 1
  %bx_hi3 = shl i32 %bx_hi, 3
  %xx0 = xor i32 %bx0_7, %bx12
  %xx1 = xor i32 %xx0, %bx_hi3
  %x_xor = shl i32 %xx1, 6

  %by0 = and i32 %by, 1
  %by0_6 = mul i32 %by0, 6
  %by1_s = lshr i32 %by, 1
  %by1 = and i32 %by1_s, 1
  %by1_3 = mul i32 %by1, 3
  %by2 = and i32 %by, 4
  %yx0 = xor i32 %by0_6, %by1_3
  %yx1 = xor i32 %yx0, %by2
  %y_low = shl i32 %yx1, 6

  %by_bank = and i32 %by, %bcfg
  %y_bank = shl i32 %by_bank, 10
  %y_xor = or i32 %y_low, %y_bank

  %xy_xor = xor i32 %x_xor, %y_xor
  %mt_y = lshr i32 %by, 2
  %mt_row = mul i32 %mt_y, %mt_stride
  %blk_base0 = add i32 %pix_off, %mt_row
  %blk_base = add i32 %blk_base0, %xy_xor

  ; Coordinate-interleaved pixel index [0..63] inside 16x4 block:
  %p_b0 = and i32 %lx, 1
  %ly0 = and i32 %ly, 1
  %p_b1 = shl i32 %ly0, 1
  %lx1 = and i32 %lx, 2
  %p_b2 = shl i32 %lx1, 1
  %ly1 = and i32 %ly, 2
  %p_b3 = shl i32 %ly1, 2
  %lx23 = and i32 %lx, 12
  %p_b45 = shl i32 %lx23, 2
  %po0 = or i32 %p_b0, %p_b1
  %po1 = or i32 %p_b2, %p_b3
  %po2 = or i32 %po0, %po1
  %pix_in_blk = or i32 %po2, %p_b45

  %di = add i32 %blk_base, %pix_in_blk
  %di64 = zext i32 %di to i64
  %dp = getelementptr inbounds i32, ptr addrspace(1) %dst, i64 %di64
  store i32 %abgr, ptr addrspace(1) %dp, align 4

  ; Lane (0,0) of every 4th horizontal block writes 0x1F1F1F1F (522133279) to flag plane:
  %bx_m3 = and i32 %bx, 3
  %l_or = or i32 %lx, %ly
  %cond_bits = or i32 %l_or, %bx_m3
  %do_flag = icmp eq i32 %cond_bits, 0
  br i1 %do_flag, label %write_flag, label %done

write_flag:
  %frow = mul i32 %by, 48
  %fcol = lshr i32 %bx, 2
  %fi = add i32 %frow, %fcol
  %fi64 = zext i32 %fi to i64
  %fp = getelementptr inbounds i32, ptr addrspace(1) %dst, i64 %fi64
  store i32 522133279, ptr addrspace(1) %fp, align 4
  br label %done

done:
  ret void
}

define void @gaokun_pack_ubwc4_half(
    ptr addrspace(1) noundef readonly "air-buffer-no-alias" %src,
    ptr addrspace(1) noundef "air-buffer-no-alias" %dst,
    ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p,
    <2 x i32> noundef %tgid,
    <2 x i32> noundef %tid2) local_unnamed_addr #0 {
entry:
  %ss = load i32, ptr addrspace(2) %p, align 16
  %p1 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 1
  %pix_off = load i32, ptr addrspace(2) %p1, align 4
  %p2 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 2
  %mt_stride = load i32, ptr addrspace(2) %p2, align 8
  %p3 = getelementptr inbounds i32, ptr addrspace(2) %p, i64 3
  %bcfg = load i32, ptr addrspace(2) %p3, align 4

  %bx = extractelement <2 x i32> %tgid, i64 0
  %by = extractelement <2 x i32> %tgid, i64 1
  %lx = extractelement <2 x i32> %tid2, i64 0
  %ly = extractelement <2 x i32> %tid2, i64 1

  ; Coalesced 128-byte row load from linear 64-bit RGhA source:
  %sx_base = shl i32 %bx, 4
  %sx = or i32 %sx_base, %lx
  %sx2 = shl i32 %sx, 1
  %sy_base = shl i32 %by, 2
  %sy = or i32 %sy_base, %ly
  %row_off = mul i32 %sy, %ss
  %si0 = add i32 %row_off, %sx2
  %si0_64 = zext i32 %si0 to i64
  %sp0 = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %si0_64
  %lo = load i32, ptr addrspace(1) %sp0, align 4
  %si1_64 = add i64 %si0_64, 1
  %sp1 = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %si1_64
  %hi = load i32, ptr addrspace(1) %sp1, align 4

  ; R (bits 15:0 of lo) -> 0..255 (exact match to native_half::kEncoded across all 65,536 FP16)
  %rb = and i32 %lo, 65535
  %rs = and i32 %rb, 32768
  %rn = icmp ne i32 %rs, 0
  %rnan = icmp ugt i32 %rb, 31744
  %rz = or i1 %rn, %rnan
  %rsat = icmp uge i32 %rb, 15360
  %rc0 = select i1 %rsat, i32 15360, i32 %rb
  %rc = select i1 %rz, i32 0, i32 %rc0
  %rh16 = trunc i32 %rc to i16
  %rhf = bitcast i16 %rh16 to half
  %rf = fpext half %rhf to float
  %rm = fmul float %rf, 2.550000e+02
  %ra = fadd float %rm, 5.000000e-01
  %rfl = call float @llvm.floor.f32(float %ra)
  %ru = fptoui float %rfl to i32

  ; G (bits 31:16 of lo) -> 0..255
  %gb = lshr i32 %lo, 16
  %gs = and i32 %gb, 32768
  %gn = icmp ne i32 %gs, 0
  %gnan = icmp ugt i32 %gb, 31744
  %gz = or i1 %gn, %gnan
  %gsat = icmp uge i32 %gb, 15360
  %gc0 = select i1 %gsat, i32 15360, i32 %gb
  %gc = select i1 %gz, i32 0, i32 %gc0
  %gh16 = trunc i32 %gc to i16
  %ghf = bitcast i16 %gh16 to half
  %gf = fpext half %ghf to float
  %gm = fmul float %gf, 2.550000e+02
  %ga = fadd float %gm, 5.000000e-01
  %gfl = call float @llvm.floor.f32(float %ga)
  %gu = fptoui float %gfl to i32

  ; B (bits 15:0 of hi) -> 0..255
  %bb = and i32 %hi, 65535
  %bs = and i32 %bb, 32768
  %bn = icmp ne i32 %bs, 0
  %bnan = icmp ugt i32 %bb, 31744
  %bz = or i1 %bn, %bnan
  %bsat = icmp uge i32 %bb, 15360
  %bc0 = select i1 %bsat, i32 15360, i32 %bb
  %bc = select i1 %bz, i32 0, i32 %bc0
  %bh16 = trunc i32 %bc to i16
  %bhf = bitcast i16 %bh16 to half
  %bf = fpext half %bhf to float
  %bm = fmul float %bf, 2.550000e+02
  %ba = fadd float %bm, 5.000000e-01
  %bfl = call float @llvm.floor.f32(float %ba)
  %bu = fptoui float %bfl to i32

  ; A (bits 31:16 of hi) -> 0..255
  %ab = lshr i32 %hi, 16
  %as = and i32 %ab, 32768
  %an = icmp ne i32 %as, 0
  %anan = icmp ugt i32 %ab, 31744
  %az = or i1 %an, %anan
  %asat = icmp uge i32 %ab, 15360
  %ac0 = select i1 %asat, i32 15360, i32 %ab
  %ac = select i1 %az, i32 0, i32 %ac0
  %ah16 = trunc i32 %ac to i16
  %ahf = bitcast i16 %ah16 to half
  %af = fpext half %ahf to float
  %am = fmul float %af, 2.550000e+02
  %aa = fadd float %am, 5.000000e-01
  %afl = call float @llvm.floor.f32(float %aa)
  %au = fptoui float %afl to i32

  ; Pack canonical 32-bit UBWC ABGR8888: 0xAABBGGRR
  %g_sh = shl i32 %gu, 8
  %b_sh = shl i32 %bu, 16
  %a_sh = shl i32 %au, 24
  %rg = or i32 %ru, %g_sh
  %ba_pk = or i32 %b_sh, %a_sh
  %abgr = or i32 %rg, %ba_pk

  ; Exact Mesa fd6 8-channel macrotile + HBB bank-swizzled block dword offset:
  %bx0 = and i32 %bx, 1
  %bx0_7 = mul i32 %bx0, 7
  %bx12 = and i32 %bx, 6
  %bx_hi = lshr i32 %bx, 1
  %bx_hi3 = shl i32 %bx_hi, 3
  %xx0 = xor i32 %bx0_7, %bx12
  %xx1 = xor i32 %xx0, %bx_hi3
  %x_xor = shl i32 %xx1, 6

  %by0 = and i32 %by, 1
  %by0_6 = mul i32 %by0, 6
  %by1_s = lshr i32 %by, 1
  %by1 = and i32 %by1_s, 1
  %by1_3 = mul i32 %by1, 3
  %by2 = and i32 %by, 4
  %yx0 = xor i32 %by0_6, %by1_3
  %yx1 = xor i32 %yx0, %by2
  %y_low = shl i32 %yx1, 6

  %by_bank = and i32 %by, %bcfg
  %y_bank = shl i32 %by_bank, 10
  %y_xor = or i32 %y_low, %y_bank

  %xy_xor = xor i32 %x_xor, %y_xor
  %mt_y = lshr i32 %by, 2
  %mt_row = mul i32 %mt_y, %mt_stride
  %blk_base0 = add i32 %pix_off, %mt_row
  %blk_base = add i32 %blk_base0, %xy_xor

  %p_b0 = and i32 %lx, 1
  %ly0 = and i32 %ly, 1
  %p_b1 = shl i32 %ly0, 1
  %lx1 = and i32 %lx, 2
  %p_b2 = shl i32 %lx1, 1
  %ly1 = and i32 %ly, 2
  %p_b3 = shl i32 %ly1, 2
  %lx23 = and i32 %lx, 12
  %p_b45 = shl i32 %lx23, 2
  %po0 = or i32 %p_b0, %p_b1
  %po1 = or i32 %p_b2, %p_b3
  %po2 = or i32 %po0, %po1
  %pix_in_blk = or i32 %po2, %p_b45

  %di = add i32 %blk_base, %pix_in_blk
  %di64 = zext i32 %di to i64
  %dp = getelementptr inbounds i32, ptr addrspace(1) %dst, i64 %di64
  store i32 %abgr, ptr addrspace(1) %dp, align 4

  %bx_m3 = and i32 %bx, 3
  %l_or = or i32 %lx, %ly
  %cond_bits = or i32 %l_or, %bx_m3
  %do_flag = icmp eq i32 %cond_bits, 0
  br i1 %do_flag, label %write_flag, label %done

write_flag:
  %frow = mul i32 %by, 48
  %fcol = lshr i32 %bx, 2
  %fi = add i32 %frow, %fcol
  %fi64 = zext i32 %fi to i64
  %fp = getelementptr inbounds i32, ptr addrspace(1) %dst, i64 %fi64
  store i32 522133279, ptr addrspace(1) %fp, align 4
  br label %done

done:
  ret void
}

attributes #0 = { mustprogress nofree norecurse nosync nounwind willreturn "frame-pointer"="all" "min-legal-vector-width"="0" "no-builtins" "no-trapping-math"="true" "stack-protector-buffer-size"="8" }

!llvm.module.flags = !{!0, !1, !2, !3, !4, !5, !6, !7, !8}
!air.kernel = !{!9, !22}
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
!9 = !{ptr @gaokun_pack_ubwc4_bgra8, !10, !11}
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
!22 = !{ptr @gaokun_pack_ubwc4_half, !10, !11}
