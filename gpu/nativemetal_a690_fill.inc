// SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later
// metal2vulkan 0c9db497, lower/simd/group.rs fill + fill_source (SIMD down).
// Use NativeMetal's per-component shuffle for the NIR backend.
        if (starts_with(op, "air.simd_shuffle_and_fill_down.") && args.size() == 4 &&
            a0() && a1() && a2() && args[3].ssa &&
            a0()->num_components == a1()->num_components && a0()->bit_size == a1()->bit_size &&
            a2()->num_components == 1 && args[3].ssa->num_components == 1 &&
            a2()->bit_size == 16 && args[3].ssa->bit_size == 16 && inst.operands.size() == 4) {
            // A literal and a runtime modulo have different Metal semantics.
            // Check AIR before deciding, as NIR can contain register loads here.
            const AirConstant *m = cur_mod_->lookup_constant(cur_fn_, inst.operands[3]);
            nir_def *width, *moves = nullptr;
            if (m && m->kind == ValueKind::ConstInt) {
                width = nir_imm_int(&b_, constant_fill_width(m->int_val));
            } else {
                nir_def *mod = as_u32(args[3].ssa);
                nir_def *bits = nir_iand(&b_, mod, nir_iadd_imm(&b_, mod, -1));
                nir_def *within = nir_iand(&b_, nir_uge_imm(&b_, mod, 2), nir_ult_imm(&b_, mod, 33));
                moves = nir_iand(&b_, nir_ieq_imm(&b_, bits, 0), within);
                width = nir_bcsel(&b_, moves, mod, nir_imm_int(&b_, 1));
            }
            meta_.uses_subgroups = true;
            nir_def *lane = nir_load_subgroup_invocation(&b_);
            nir_def *mask = nir_iadd_imm(&b_, width, -1);
            nir_def *index = nir_iand(&b_, lane, mask);
            nir_def *sum = nir_iadd(&b_, index, as_u32(a2()));
            nir_def *source = nir_iadd(&b_, nir_isub(&b_, lane, index), nir_iand(&b_, sum, mask));
            auto read_lane = [&](nir_def *v) { return _nir_build_shuffle(&b_, v, source); };
            nir_def *data = apply_per_comp(a0(), read_lane);
            nir_def *fill = apply_per_comp(a1(), read_lane);
            out.ssa = nir_bcsel(&b_, nir_ult(&b_, sum, width), data, fill);
            if (moves) out.ssa = nir_bcsel(&b_, moves, out.ssa, a0());
            return true;
        }
