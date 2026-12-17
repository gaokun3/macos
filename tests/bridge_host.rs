// SPDX-License-Identifier: MIT
// Host-only transport test. Software retirement does not execute shaders.
fn main() -> Result<(), String> {
    let path =
        std::ffi::CString::new(std::env::args().nth(1).ok_or("missing Turnip dylib")?).unwrap();
    // Resolve only the in-process test fixture's public counter.
    let symbol = unsafe { libc::dlsym(libc::RTLD_DEFAULT, c"host_gpu_submissions".as_ptr()) };
    if symbol.is_null() {
        return Err("missing host fixture".into());
    }
    let count: unsafe extern "C" fn() -> u32 = unsafe { std::mem::transmute(symbol) };
    let (device, _registry) = open(&path, c".")?;
    let library = crate::library::Library::from_air(FIXTURE_AIR).map_err(|e| format!("{e:?}"))?;
    let start = unsafe { count() };
    submit_compute(&device, &library)?;
    let middle = unsafe { count() };
    if middle <= start {
        return Err("no compute submission".into());
    }
    let mut desc = TextureDescriptor::texture_2d(PixelFormat::RGBA8Unorm, 64, 64, false);
    desc.usage = TextureUsage::RENDER_TARGET;
    desc.resource_options = ResourceOptions::private();
    let target = Texture::allocate(&device, &desc).map_err(|e| format!("{e:?}"))?;
    draw_quad(&device, &library, &target, None)?;
    let end = unsafe { count() };
    if end <= middle {
        return Err("no draw submission".into());
    }
    println!(
        "PASS host AIR -> metal2vulkan -> Turnip Darwin -> A690 queue: {start} -> {middle} -> {end}. Simulated fences only. No pixel claim."
    );
    Ok(())
}
