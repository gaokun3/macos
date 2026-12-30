// SPDX-License-Identifier: BSD-2-Clause-Patent
// Mesa 85fda3b3 tu_query_pool.cc, !has_event_write_sample_count.
// Keep NativeMetal's 32-byte slots (begin, accumulator, end, padding).
static NmEmitStatus a690_sample_count(IbWriter &writer, uint64_t dest) {
    NmEmitStatus st = writer.emit_reg32(A6XX_RB_SAMPLE_COUNTER_CNTL(.copy = true));
    if (st != NM_EMIT_OK) return st;
    st = writer.emit_reg64(pack_A6XX_RB_SAMPLE_COUNTER_BASE({.qword = 0u}), dest);
    if (st != NM_EMIT_OK) return st;
    const uint32_t event = ZPASS_DONE;
    return writer.emit_pkt7(CP_EVENT_WRITE, &event, 1);
}

NmEmitStatus emit_oq_begin(IbWriter &writer, uint64_t slot_va, bool need_wfi) {
    if (!slot_va || (slot_va & 31u)) return NM_EMIT_ERR_INVALID_ALIGNMENT;
    if (need_wfi) {
        NmEmitStatus st = writer.emit_pkt7(CP_WAIT_FOR_IDLE, nullptr, 0);
        if (st != NM_EMIT_OK) return st;
    }
    return a690_sample_count(writer, slot_va);
}

NmEmitStatus emit_oq_end(IbWriter &writer, uint64_t slot_va) {
    if (!slot_va || (slot_va & 31u)) return NM_EMIT_ERR_INVALID_ALIGNMENT;
    const uint64_t end = slot_va + 16u;
    const uint64_t accum = slot_va + 8u;
    const uint32_t sentinel[] = {uint32_t(end), uint32_t(end >> 32), ~0u, ~0u};
    NmEmitStatus st = writer.emit_pkt7(CP_MEM_WRITE, sentinel, 4);
    if (st != NM_EMIT_OK) return st;
    st = writer.emit_pkt7(CP_WAIT_MEM_WRITES, nullptr, 0);
    if (st != NM_EMIT_OK) return st;
    st = a690_sample_count(writer, end);
    if (st != NM_EMIT_OK) return st;
    const uint32_t wait[] = {
        CP_WAIT_REG_MEM_0_FUNCTION(WRITE_NE) | CP_WAIT_REG_MEM_0_POLL(POLL_MEMORY),
        uint32_t(end), uint32_t(end >> 32), CP_WAIT_REG_MEM_3_REF(~0u),
        CP_WAIT_REG_MEM_4_MASK(~0u), CP_WAIT_REG_MEM_5_DELAY_LOOP_CYCLES(16),
    };
    st = writer.emit_pkt7(CP_WAIT_REG_MEM, wait, 6);
    if (st != NM_EMIT_OK) return st;
    const uint32_t delta[] = {
        CP_MEM_TO_MEM_0_DOUBLE | CP_MEM_TO_MEM_0_NEG_C,
        uint32_t(accum), uint32_t(accum >> 32), uint32_t(accum), uint32_t(accum >> 32),
        uint32_t(end), uint32_t(end >> 32), uint32_t(slot_va), uint32_t(slot_va >> 32),
    };
    st = writer.emit_pkt7(CP_MEM_TO_MEM, delta, 9);
    if (st != NM_EMIT_OK) return st;
    return writer.emit_pkt7(CP_WAIT_MEM_WRITES, nullptr, 0);
}
