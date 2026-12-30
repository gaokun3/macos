// SPDX-License-Identifier: BSD-2-Clause-Patent
// Inside _stagedTiledCopyFromTexture after the mip/slice geometry checks.
// Replace a detile + temporary BO + upload with a single buffer/texture
// command. The buffer side is a linear texture, as in the linear copy path.
    const bool upload = s->_layout == NM_LAYOUT_LINEAR && d->_layout == NM_LAYOUT_TILED_6_3;
    const bool download = d->_layout == NM_LAYOUT_LINEAR && s->_layout == NM_LAYOUT_TILED_6_3;
    const auto &sr = s->_res;
    const auto &dr = d->_res;
    const bool disjoint = sr.gpu_va < dr.gpu_va ? sr.size_bytes <= dr.gpu_va - sr.gpu_va
                                                : dr.size_bytes <= sr.gpu_va - dr.gpu_va;
    if ((upload || download) && sFmt == dFmt &&
        (sFmt == NM_FMT_RGBA8_UNORM || sFmt == NM_FMT_BGRA8_UNORM) &&
        sr.token_id && dr.token_id && sr.token_id != dr.token_id && disjoint &&
        sr.gpu_va && dr.gpu_va && !s->_iosurface && !d->_iosurface &&
        !s->_iosurfaceShadowRoot && !d->_iosurfaceShadowRoot &&
        nm_v2_tex_hw_sample_count(s) == 1 && nm_v2_tex_hw_sample_count(d) == 1 &&
        sw <= 0x3fff && sh <= 0x3fff && dw <= 0x3fff && dh <= 0x3fff &&
        srcPitch >= sw * 4 && dstPitch >= dw * 4 && srcPitch <= 0x3ffc0 && dstPitch <= 0x3ffc0 &&
        !((srcPitch | dstPitch | (sr.gpu_va + srcOff) | (dr.gpu_va + dstOff)) & 63) &&
        sourceSize.width && sourceSize.height && !getenv("GK_A2D_STAGE")) {
        const MTLOrigin origin = upload ? sourceOrigin : destinationOrigin;
        const uint64_t base = upload ? srcOff : dstOff;
        const uint64_t pitch = upload ? srcPitch : dstPitch;
        const uint64_t capacity = upload ? sr.size_bytes : dr.size_bytes;
        const uint64_t delta = origin.y * pitch + origin.x * 4;
        const uint64_t extent = (sourceSize.height - 1) * pitch + sourceSize.width * 4;
        if (!(delta & 63) && base <= capacity && delta <= capacity - base &&
            extent <= capacity - base - delta) {
            std::vector<NMV2CmdPhysAccess> access;
            nm_v2_append_texture_accesses(access, s, NO);
            nm_v2_append_texture_accesses(access, d, YES);
            if (![_cmdBuf _recordCommandAccesses:access allowSplit:YES outDidSplit:nullptr]) return YES;
            [_cmdBuf->_retainedObjects addObject:s];
            [_cmdBuf->_retainedObjects addObject:d];
            const int32_t result = upload ? nm_v2_batch_blit_copy_buffer_to_texture(
                _cmdBuf->_batch, sr.token_id, sr.token_generation, sr.token_kind, sr.token_flags,
                base + delta, (uint32_t)pitch, dr.token_id, dr.token_generation, dr.token_kind, dr.token_flags,
                dstOff, (uint32_t)dw, (uint32_t)dh, (uint32_t)dstPitch,
                (uint32_t)destinationOrigin.x, (uint32_t)destinationOrigin.y,
                (uint32_t)sourceSize.width, (uint32_t)sourceSize.height)
                : nm_v2_batch_blit_copy_texture_to_buffer(
                _cmdBuf->_batch, sr.token_id, sr.token_generation, sr.token_kind, sr.token_flags,
                srcOff, (uint32_t)sw, (uint32_t)sh, (uint32_t)srcPitch,
                (uint32_t)sourceOrigin.x, (uint32_t)sourceOrigin.y,
                (uint32_t)sourceSize.width, (uint32_t)sourceSize.height,
                dr.token_id, dr.token_generation, dr.token_kind, dr.token_flags, base + delta, (uint32_t)pitch);
            if (result != NM_V2_OK) {
                NMV2_LOCK(_cmdBuf) { _cmdBuf->_error = nm_make_error(result, @"A690 direct mip copy failed"); }
            } else _cmdBuf->_hasGpuCommands = YES;
            return YES;
        }
    }
