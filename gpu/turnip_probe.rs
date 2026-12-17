// SPDX-License-Identifier: MIT
// Included below the pinned AdrenoMetal bridge's AIR compute/draw self-tests.
// Only the headless path is used. No compositor, external image or display access.
fn main() -> Result<(), String> {
    let ins = unsafe {
        metal2vulkan_runtime::Instance::without_presentation(
            Some(std::path::Path::new("libvulkan.so.1")),
            &[],
            &[],
        )
    }
    .map_err(|e| format!("Vulkan instance: {e:?}"))?;
    let ps = ins.physical_devices().map_err(|e| format!("{e:?}"))?;
    if ps.len() != 1 {
        return Err(format!("expected a single Turnip GPU, saw {}", ps.len()));
    }
    let p = &ps[0];
    // SAFETY: the physical device originates from this instance.
    let props = unsafe { ins.raw().1.get_physical_device_properties(p.raw()) };
    let name = unsafe { std::ffi::CStr::from_ptr(props.device_name.as_ptr()) }.to_string_lossy();
    println!(
        "physical={name} vendor={:#x} device={:#x} api={:#x}",
        props.vendor_id, props.device_id, props.api_version
    );
    if props.vendor_id != 0x5143
        || props.device_id != 0x6090000
        || !name.contains("Turnip")
        || !name.contains("690")
    {
        return Err("refusing non-Turnip or wrong GPU".into());
    }
    let caps = p
        .check()
        .map_err(|e| format!("metal2vulkan floor: {e:?}"))?;
    println!(
        "calibrated_timestamps={}",
        caps.extensions.contains(&c"VK_EXT_calibrated_timestamps")
    );
    let (dev, _registry) = open(c"libvulkan.so.1", c".")?;
    let lib = crate::library::Library::from_air(FIXTURE_AIR).map_err(|e| format!("{e:?}"))?;
    let count = compute(&dev, &lib)?;
    println!("AIR scale_and_offset samples=1000 mismatches={count}");
    if count != 0 {
        return Err("compute readback failed".into());
    }
    let count = render(&dev, &lib)?;
    println!("AIR colored_vertex+colored_fragment pixels=4096 mismatches={count}");
    if count != 0 {
        return Err("draw readback failed".into());
    }
    if std::env::args().nth(1).as_deref() == Some("--panel") {
        panel(&dev, &lib)?;
    }
    println!("PASS A690 Metal AIR -> SPIR-V -> Mesa Turnip");
    Ok(())
}

// Exercise the same AIR entry points as AdrenoMetal's draw_quad, using a
// desktop-size BGRA attachment. Alternate quadrants and encode a unique
// green value each frame. No surface presentation and no hardware clock calls.
fn panel(device: &Device, lib: &crate::library::Library) -> Result<(), String> {
    const W: usize = 2560;
    const H: usize = 1600;
    const PITCH: usize = W * 4;
    const N: usize = 32;
    const WARM: usize = 2;
    let vertex = lib
        .new_function_with_name("colored_vertex")
        .map_err(|e| format!("{e:?}"))?;
    let fragment = lib
        .new_function_with_name("colored_fragment")
        .map_err(|e| format!("{e:?}"))?;
    let mut desc =
        RenderPipelineDescriptor::new(StageSource::Function(vertex.function_descriptor()));
    desc.fragment = Some(StageSource::Function(fragment.function_descriptor()));
    desc.color_attachments[0] = Some(ColorAttachmentDescriptor::new(PixelFormat::BGRA8Unorm));
    let state = crate::pipelines::render(device, &desc)?;
    let mut td = TextureDescriptor::texture_2d(PixelFormat::BGRA8Unorm, W as u64, H as u64, false);
    td.usage = TextureUsage::RENDER_TARGET;
    td.resource_options = ResourceOptions::private();
    let target = Texture::allocate(device, &td)?;
    let shared = |data: &[u8]| {
        Buffer::allocate(
            device,
            data.len() as u64,
            ResourceOptions::shared(),
            Some(data),
        )
        .map_err(|e| format!("{e:?}"))
    };
    let readback = Buffer::allocate(device, (PITCH * H) as u64, ResourceOptions::shared(), None)
        .map_err(|e| format!("{e:?}"))?;
    let queue = device.new_command_queue(4).map_err(|e| format!("{e:?}"))?;
    let mut times = Vec::with_capacity(N);
    let mut pass = RenderPassDescriptor::default();
    let color = &mut pass.color_attachments[0];
    color.texture = Some((*target).clone());
    color.load_action = LoadAction::Clear;
    color.store_action = StoreAction::Store;
    color.clear_color = ClearColor::new(0.0, 0.0, 1.0, 1.0);
    for f in 0..N + WARM {
        let (x, y) = ((f & 1) as f32 - 1.0, 1.0 - ((f >> 1) & 1) as f32);
        let verts = [
            [x, y],
            [x + 1.0, y],
            [x, y - 1.0],
            [x + 1.0, y],
            [x + 1.0, y - 1.0],
            [x, y - 1.0],
        ];
        let positions = shared(
            &verts
                .into_iter()
                .flatten()
                .flat_map(f32::to_le_bytes)
                .collect::<Vec<_>>(),
        )?;
        let green = (f * 7 + 1) as u8;
        let colors = shared(
            &(0..6)
                .flat_map(|_| [1.0, green as f32 / 255.0, 0.0, 1.0])
                .flat_map(f32::to_le_bytes)
                .collect::<Vec<_>>(),
        )?;
        let began = std::time::Instant::now();
        let cb = queue.command_buffer().map_err(|e| format!("{e:?}"))?;
        let mut draw = cb
            .render_command_encoder(&pass)
            .map_err(|e| format!("{e:?}"))?;
        draw.set_render_pipeline_state(&state)
            .map_err(|e| format!("{e:?}"))?;
        draw.set_vertex_buffer(Some(&positions), 0, 0)
            .map_err(|e| format!("{e:?}"))?;
        draw.set_vertex_buffer(Some(&colors), 0, 1)
            .map_err(|e| format!("{e:?}"))?;
        draw.draw_primitives(PrimitiveType::Triangle, 0, 6, 1, 0)
            .map_err(|e| format!("{e:?}"))?;
        draw.end_encoding();
        let mut blit = cb.blit_command_encoder().map_err(|e| format!("{e:?}"))?;
        blit.copy_from_texture_to_buffer(
            &target,
            metal2vulkan_runtime::TexturePlace::default(),
            [W as u32, H as u32, 1],
            &readback,
            metal2vulkan_runtime::BufferLayout {
                offset: 0,
                bytes_per_row: PITCH as u64,
                bytes_per_image: (PITCH * H) as u64,
            },
        )
        .map_err(|e| format!("{e:?}"))?;
        blit.end_encoding();
        finish(
            &cb,
            &queue,
            vec![
                positions.ownership.clone(),
                colors.ownership.clone(),
                target.ownership.clone(),
                readback.ownership.clone(),
                state.ownership.clone(),
            ],
        )?;
        if f >= WARM {
            times.push(began.elapsed().as_micros())
        }
        let ptr = readback.contents().ok_or("no readback")?;
        // SAFETY: the command has completed and the owning buffer stays
        // alive. No other command is allowed to write the buffer here.
        let bytes = unsafe { std::slice::from_raw_parts(ptr.as_ptr(), PITCH * H) };
        for (j, px) in bytes.chunks_exact(4).enumerate() {
            let q = usize::from(j % W >= W / 2) + 2 * usize::from(j / W >= H / 2);
            let want = if q == (f & 3) {
                [0, green, 255, 255]
            } else {
                [255, 0, 0, 255]
            };
            if px != want {
                return Err(format!(
                    "frame={f} x={} y={} got={px:?} expected={want:?}",
                    j % W,
                    j / W
                ));
            }
        }
    }
    times.sort_unstable();
    println!(
        "BGRA8 {W}x{H} frames={N} pixels={} mismatches=0 warmup={WARM} encode_blit_wait_median_us={} p95_us={} max_us={}",
        N * W * H,
        (times[N / 2 - 1] + times[N / 2]) / 2,
        times[(N * 95).div_ceil(100) - 1],
        times[N - 1]
    );
    Ok(())
}
